#include <Arduino.h>
#include <driver/i2s.h>

#define I2S_WS  D0
#define I2S_SCK D1
#define I2S_SD  D2

void InitI2S();
void AudioRecordingTask(void* pArg);

const int AudioDurationPerFileWriteInMs = 500;
const int SampleRate = 16000;
const i2s_bits_per_sample_t BitsPerSample = I2S_BITS_PER_SAMPLE_16BIT;
const i2s_channel_t NumChannels = I2S_CHANNEL_MONO;
const int BytesPerSecond = NumChannels * SampleRate * BitsPerSample / 8;
const int DMACopyBufferSizeInBytes = BytesPerSecond * AudioDurationPerFileWriteInMs / 1000;

DMA_ATTR static uint8_t DMACopyBuffer[DMACopyBufferSizeInBytes];

const int SDCardWriteSpeed = 180;
const int TimeToWriteDataToFileInMs = DMACopyBufferSizeInBytes / SDCardWriteSpeed;
const int ExtraProcessingTimeInMs = 5;
const int EstimatedTimeToProcessAudioBufferInMs = TimeToWriteDataToFileInMs + ExtraProcessingTimeInMs;
const int TotalNumSamples = EstimatedTimeToProcessAudioBufferInMs * SampleRate / 1000;

const int NumSamplesPerBuffer_MediumLatency = 256;
const int NumSamplesPerBuffer = min(NumSamplesPerBuffer_MediumLatency, 1024);
const int NumBuffers = min(max(int(float(TotalNumSamples / NumSamplesPerBuffer) + 1.0f), 2), 128);

void setup()
{
  Serial.begin(115200);
  delay(200);
  Serial.printf("\n\n********* Audio Streaming with ESP32-C3 *********\n\n");

  InitI2S();

  const int stackSize = 1024 * 3;
  xTaskCreate(AudioRecordingTask, "AudioRecordingTask", stackSize, NULL, 1, NULL);
}

void loop()
{
}

void AudioRecordingTask(void* pArg)
{
  size_t numBytesRead;

  i2s_read(I2S_NUM_0, (void*)DMACopyBuffer, DMACopyBufferSizeInBytes, &numBytesRead, portMAX_DELAY);
  
  Serial.printf("\nStreaming audio continuously...\n");

  while (true)
  {
    i2s_read(I2S_NUM_0, (void*)DMACopyBuffer, DMACopyBufferSizeInBytes, &numBytesRead, portMAX_DELAY);
    
    Serial.printf("Block start: ");
    for(int i = 0; i < 16; i++) {
      Serial.printf("%02X ", DMACopyBuffer[i]);
    }
    Serial.printf("\n");
  }

  vTaskDelete(NULL);
}

void InitI2S()
{
  i2s_config_t i2s_config =
  {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SampleRate,
    .bits_per_sample = BitsPerSample,
    .channel_format = I2S_CHANNEL_FMT_ONLY_RIGHT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = 0,
    .dma_buf_count = NumBuffers,
    .dma_buf_len = NumSamplesPerBuffer,
    .use_apll = true,
    .mclk_multiple =I2S_MCLK_MULTIPLE_384,
  };

  i2s_driver_install(I2S_NUM_0, &i2s_config, 0, NULL);

  const i2s_pin_config_t pin_config =
  {
    .bck_io_num = I2S_SCK,
    .ws_io_num = I2S_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_SD
  };

  i2s_set_pin(I2S_NUM_0, &pin_config);
}