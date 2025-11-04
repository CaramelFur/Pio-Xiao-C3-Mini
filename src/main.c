#include <stdio.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s.h"
#include "driver/gpio.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "lwip/err.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/netdb.h"

#include "wifi-pass.h" // Include WiFi credentials

// TCP Server Configuration
#define TCP_PORT 4444

#define I2S_WS_PIN GPIO_NUM_2  // D0 on Seeed XIAO ESP32-C3
#define I2S_SCK_PIN GPIO_NUM_3 // D1 on Seeed XIAO ESP32-C3
#define I2S_SD_PIN GPIO_NUM_4  // D2 on Seeed XIAO ESP32-C3

static const char *TAG = "i2s_streamer";

// User-configurable parameters
#define SAMPLE_RATE 48000
#define BITS_PER_SAMPLE_VAL 32

// Fixed configuration
#define NUM_CHANNELS_VAL 1
#define READ_DURATION_MS 100
#define NUM_SAMPLES_PER_BUFFER 1024

// Calculated values
#define BYTES_PER_SECOND ((NUM_CHANNELS_VAL * SAMPLE_RATE * BITS_PER_SAMPLE_VAL) / 8)
#define DMA_BUFFER_SIZE_BYTES ((BYTES_PER_SECOND * READ_DURATION_MS) / 1000)
#define DMA_BUF_COUNT 16

DMA_ATTR static uint8_t s_dma_copy_buffer[DMA_BUFFER_SIZE_BYTES];
DMA_ATTR static int16_t s_converted_buffer_16[DMA_BUFFER_SIZE_BYTES / 4];

static int client_socket = -1;
static bool wifi_connected = false;

static void audio_recording_task(void *arg);
static esp_err_t init_i2s(void);
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);
static void wifi_init_sta(void);
static void tcp_server_task(void *pvParameters);

static void send_wav_header(int socket)
{
  uint8_t wav_header[44];
  uint32_t data_size = 0xFFFFFFFF;
  uint32_t file_size = 0xFFFFFFFF;
  uint16_t audio_format = 1;
  uint16_t num_channels = NUM_CHANNELS_VAL;
  uint32_t sample_rate = SAMPLE_RATE;
  uint16_t bits_per_sample = 16;
  uint32_t byte_rate = sample_rate * num_channels * (bits_per_sample / 8);
  uint16_t block_align = num_channels * (bits_per_sample / 8);
  
  memcpy(&wav_header[0], "RIFF", 4);
  memcpy(&wav_header[4], &file_size, 4);
  memcpy(&wav_header[8], "WAVE", 4);
  memcpy(&wav_header[12], "fmt ", 4);
  uint32_t fmt_size = 16;
  memcpy(&wav_header[16], &fmt_size, 4);
  memcpy(&wav_header[20], &audio_format, 2);
  memcpy(&wav_header[22], &num_channels, 2);
  memcpy(&wav_header[24], &sample_rate, 4);
  memcpy(&wav_header[28], &byte_rate, 4);
  memcpy(&wav_header[32], &block_align, 2);
  memcpy(&wav_header[34], &bits_per_sample, 2);
  memcpy(&wav_header[36], "data", 4);
  memcpy(&wav_header[40], &data_size, 4);
  
  send(socket, wav_header, 44, 0);
}

static size_t convert_24bit_to_16bit(const uint8_t *input, int16_t *output, size_t input_bytes)
{
  size_t num_samples = input_bytes / 4;
  
  for (size_t i = 0; i < num_samples; i++)
  {
    uint8_t byte0 = input[i * 4 + 1];
    uint8_t byte1 = input[i * 4 + 2];
    uint8_t byte2 = input[i * 4 + 3];
    
    int32_t value = (byte0) | (byte1 << 8) | (byte2 << 16);
    
    if (value & 0x800000)
    {
      value |= 0xFF000000;
    }
    
    int32_t shifted = value >> 8;
    output[i] = (int16_t)shifted;
  }
  
  return num_samples;
}

void app_main(void)
{
  // wait for usb serial connection
  vTaskDelay(pdMS_TO_TICKS(2000));

  ESP_LOGI(TAG, "\n\n********* Audio Streaming with ESP32-C3 *********\n");

  // Initialize NVS (required for WiFi)
  esp_err_t ret = nvs_flash_init();
  if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_ERROR_CHECK(nvs_flash_erase());
    ret = nvs_flash_init();
  }
  ESP_ERROR_CHECK(ret);

  // Initialize WiFi
  ESP_LOGI(TAG, "Initializing WiFi...");
  wifi_init_sta();

  // Wait for WiFi connection
  while (!wifi_connected)
  {
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  ESP_LOGI(TAG, "WiFi connected!");

  // Initialize I2S
  esp_err_t err = init_i2s();
  if (err != ESP_OK)
  {
    ESP_LOGE(TAG, "Failed to initialise I2S (err=%d)", err);
    return;
  }

  // Start TCP server task
  xTaskCreate(tcp_server_task, "tcp_server", 4096, NULL, tskIDLE_PRIORITY + 2, NULL);

  // Start audio recording task
  const uint32_t stack_depth_words = 1024 * 3;
  BaseType_t task_created = xTaskCreate(audio_recording_task, "AudioRecordingTask", stack_depth_words, NULL, tskIDLE_PRIORITY + 1, NULL);
  if (task_created != pdPASS)
  {
    ESP_LOGE(TAG, "Unable to create AudioRecordingTask");
  }
}

static void audio_recording_task(void *arg)
{
  size_t num_bytes_read = 0;

  esp_err_t err = i2s_read(I2S_NUM_0, (void *)s_dma_copy_buffer, DMA_BUFFER_SIZE_BYTES, &num_bytes_read, portMAX_DELAY);
  if (err != ESP_OK)
  {
    ESP_LOGE(TAG, "Initial i2s_read failed (err=%d)", err);
    vTaskDelete(NULL);
    return;
  }

  ESP_LOGI(TAG, "Streaming audio continuously...");

  while (true)
  {
    err = i2s_read(I2S_NUM_0, (void *)s_dma_copy_buffer, DMA_BUFFER_SIZE_BYTES, &num_bytes_read, portMAX_DELAY);
    if (err != ESP_OK)
    {
      ESP_LOGE(TAG, "i2s_read failed (err=%d)", err);
      continue;
    }

    size_t num_samples = convert_24bit_to_16bit(s_dma_copy_buffer, s_converted_buffer_16, num_bytes_read);

    if (client_socket >= 0)
    {
      int to_write = num_samples * sizeof(int16_t);
      int written = 0;
      while (to_write > 0)
      {
        int sent = send(client_socket, ((uint8_t *)s_converted_buffer_16) + written, to_write, 0);
        if (sent < 0)
        {
          ESP_LOGE(TAG, "Error occurred during sending: errno %d", errno);
          close(client_socket);
          client_socket = -1;
          ESP_LOGI(TAG, "Client disconnected");
          break;
        }
        written += sent;
        to_write -= sent;
      }
    }
  }

  vTaskDelete(NULL);
}

static esp_err_t init_i2s(void)
{
  i2s_config_t i2s_config = {0};
  i2s_config.mode = I2S_MODE_MASTER | I2S_MODE_RX;
  i2s_config.sample_rate = SAMPLE_RATE;
  i2s_config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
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
  if (err != ESP_OK)
  {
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

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
  {
    esp_wifi_connect();
  }
  else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
  {
    ESP_LOGI(TAG, "WiFi disconnected, reconnecting...");
    wifi_connected = false;
    esp_wifi_connect();
  }
  else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
  {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    wifi_connected = true;
  }
}

static void wifi_init_sta(void)
{
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));

  esp_event_handler_instance_t instance_any_id;
  esp_event_handler_instance_t instance_got_ip;
  ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                      ESP_EVENT_ANY_ID,
                                                      &wifi_event_handler,
                                                      NULL,
                                                      &instance_any_id));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                      IP_EVENT_STA_GOT_IP,
                                                      &wifi_event_handler,
                                                      NULL,
                                                      &instance_got_ip));

  wifi_config_t wifi_config = {
      .sta = {
          .ssid = WIFI_SSID,
          .password = WIFI_PASS,
          .threshold.authmode = WIFI_AUTH_WPA2_PSK,
      },
  };
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
  ESP_ERROR_CHECK(esp_wifi_start());

  ESP_LOGI(TAG, "WiFi initialization completed");
}

static void tcp_server_task(void *pvParameters)
{
  char addr_str[128];
  int addr_family = AF_INET;
  int ip_protocol = 0;
  struct sockaddr_in dest_addr;

  dest_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  dest_addr.sin_family = AF_INET;
  dest_addr.sin_port = htons(TCP_PORT);
  ip_protocol = IPPROTO_IP;

  int listen_sock = socket(addr_family, SOCK_STREAM, ip_protocol);
  if (listen_sock < 0)
  {
    ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
    vTaskDelete(NULL);
    return;
  }

  int opt = 1;
  setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  ESP_LOGI(TAG, "Socket created");

  int err = bind(listen_sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
  if (err != 0)
  {
    ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
    ESP_LOGE(TAG, "IPPROTO: %d", addr_family);
    close(listen_sock);
    vTaskDelete(NULL);
    return;
  }
  ESP_LOGI(TAG, "Socket bound, port %d", TCP_PORT);

  err = listen(listen_sock, 1);
  if (err != 0)
  {
    ESP_LOGE(TAG, "Error occurred during listen: errno %d", errno);
    close(listen_sock);
    vTaskDelete(NULL);
    return;
  }

  while (1)
  {
    ESP_LOGI(TAG, "Socket listening on port %d", TCP_PORT);

    struct sockaddr_in source_addr;
    socklen_t addr_len = sizeof(source_addr);
    int sock = accept(listen_sock, (struct sockaddr *)&source_addr, &addr_len);
    if (sock < 0)
    {
      ESP_LOGE(TAG, "Unable to accept connection: errno %d", errno);
      break;
    }

    // Convert ip address to string
    inet_ntoa_r(((struct sockaddr_in *)&source_addr)->sin_addr, addr_str, sizeof(addr_str) - 1);
    ESP_LOGI(TAG, "Socket accepted from %s", addr_str);

    // Close previous client if any
    if (client_socket >= 0)
    {
      close(client_socket);
      ESP_LOGI(TAG, "Closed previous client connection");
    }

    // Set the new client
    client_socket = sock;
    
    // Send WAV header
    ESP_LOGI(TAG, "Sending WAV header to client");
    send_wav_header(client_socket);

    // Wait for the client to disconnect (detected in audio_recording_task)
    while (client_socket >= 0)
    {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }

  close(listen_sock);
  vTaskDelete(NULL);
}
