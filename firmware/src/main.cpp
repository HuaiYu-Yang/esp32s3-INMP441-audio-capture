// ESP32-S3 + W25Q64 local file store + Flask control server demo
// First-pass capabilities:
// 1. Connects to Wi-Fi and syncs UTC+8 time
// 2. Polls Flask server for download tasks
// 3. Downloads WAV/RAW assets from Flask into W25Q64
// 4. Exposes local HTTP API for status / list / download / delete
// 5. Uses a non-interruptible download state machine

#include <Arduino.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <ESP_I2S.h>
#include <FastLED.h>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <ctype.h>
#include <stddef.h>
#include <string.h>
#include <time.h>

#include "embedded_flash_fs.h"

// WebServer/HTTPClient/JSON handling in Arduino's main loop needs a larger loopTask stack.
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// W25Q64 SPI pins. Change to match your board.
static constexpr int PIN_W25_CS = 10;
static constexpr int PIN_W25_SCK = 12;
static constexpr int PIN_W25_MISO = 13;
static constexpr int PIN_W25_MOSI = 11;

// Trigger latency test pins.
// Default wiring:
// - PIN_TRIGGER_IN held low by internal pulldown
// - Button/switch drives PIN_TRIGGER_IN to 3.3V on trigger
// - PIN_TRIGGER_OUT observed by scope/logic analyzer for IRQ latency
// - PIN_CAPTURE_READY_OUT observed for "first I2S chunk arrived after trigger"
// - PIN_FLASH_WRITE_OUT observed by scope/logic analyzer for first flash-write timing
static constexpr int PIN_TRIGGER_IN = 4;
static constexpr int PIN_TRIGGER_OUT = 5;
static constexpr int PIN_FLASH_WRITE_OUT = 6;
static constexpr int PIN_CAPTURE_READY_OUT = 7;
static constexpr uint32_t TRIGGER_DEBOUNCE_US = 50000;
static constexpr uint32_t TRIGGER_OUTPUT_PULSE_US = 5000;
static constexpr uint32_t FLASH_WRITE_OUTPUT_PULSE_US = 5000;
static constexpr uint32_t CAPTURE_READY_OUTPUT_PULSE_US = 5000;

// INMP441 I2S pins. Change these to match your board wiring.
static constexpr int PIN_I2S_BCLK = 16;
static constexpr int PIN_I2S_WS = 17;
static constexpr int PIN_I2S_DIN = 18;
// INMP441 L/R tied to GND means left channel. Keep slot config at LEFT.
static constexpr int PIN_WS2812 = 48;
static constexpr uint8_t WS2812_BRIGHTNESS = 32;

// Network config.
static constexpr const char *WIFI_SSID = "bamboo2.4g";
static constexpr const char *WIFI_PASSWORD = "Aa123456";
static constexpr const char *SERVER_BASE_URL = "http://10.127.10.22:5000";
static constexpr const char *DEVICE_ID = "esp32s3-w25q64-01";
static constexpr uint16_t DEVICE_HTTP_PORT = 80;
static constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 15000;
static constexpr uint32_t HEARTBEAT_INTERVAL_MS = 3000;
static constexpr uint32_t POLL_INTERVAL_MS = 2000;
static constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 5000;

// Time config.
static constexpr long UTC8_OFFSET_SECONDS = 8L * 3600L;

// W25Q64 config.
static constexpr uint32_t SPI_FREQ_HZ = 12UL * 1000UL * 1000UL;
static constexpr uint32_t W25_TOTAL_BYTES = 8UL * 1024UL * 1024UL;
static constexpr uint32_t W25_PAGE_SIZE = 256;
static constexpr uint32_t W25_SECTOR_SIZE = 4096;

// Simplified file system layout.
static constexpr uint32_t FS_META_ADDR = 0x000000;
static constexpr uint32_t FS_DATA_ADDR = 0x010000;  // reserve 64 KB for metadata/future use
static constexpr uint32_t FS_MAGIC = 0x46533130;    // "FS10"
static constexpr uint32_t FS_VERSION = 3;
static constexpr size_t MAX_FILES = 24;
static constexpr size_t FILE_NAME_LEN = 64;
static constexpr size_t MAX_BASE_NAME_LEN = 20;
static constexpr size_t MAX_FREE_EXTENTS = 16;
static constexpr bool FORCE_W25_FORMAT_ON_BOOT = false;

// Capture config.
static constexpr uint32_t CAPTURE_SAMPLE_RATE = 44100;
static constexpr uint32_t CAPTURE_DURATION_MS = 10000;
static constexpr uint32_t CAPTURE_MAX_BYTES = (CAPTURE_SAMPLE_RATE * 2 * CAPTURE_DURATION_MS) / 1000;
static constexpr uint32_t CAPTURE_READ_BYTES = 64;
static constexpr size_t WAV_HEADER_SIZE = 44;
static constexpr size_t RECORD_PIPE_CHUNK_BYTES = 1024;
static constexpr size_t RECORD_PIPE_CHUNK_COUNT = 8;

// Storage format ids.
static constexpr uint8_t FILE_FORMAT_RAW = 1;
static constexpr uint8_t FILE_FORMAT_WAV = 2;

SPIClass w25spi(FSPI);
SPISettings w25SpiSettings(SPI_FREQ_HZ, MSBFIRST, SPI_MODE0);
WebServer httpServer(DEVICE_HTTP_PORT);

SemaphoreHandle_t gFlashMutex = nullptr;
SemaphoreHandle_t gStateMutex = nullptr;

#pragma pack(push, 1)
struct DownloadTask {
  uint32_t taskId;
  uint32_t durationMs;
  char taskType[24];
  char assetName[96];
  char assetUrl[256];
};
#pragma pack(pop)

using FsState = embedded_flash_fs::State<MAX_FILES, FILE_NAME_LEN, MAX_FREE_EXTENTS>;
using FsHeader = embedded_flash_fs::Header<MAX_FILES, FILE_NAME_LEN, MAX_FREE_EXTENTS>;
using FileEntry = embedded_flash_fs::Entry<FILE_NAME_LEN>;

static_assert(sizeof(FsState) < W25_SECTOR_SIZE, "FsState must fit in one metadata sector");

// Manual prototypes to avoid Arduino .ino auto-prototype issues with template aliases/custom structs.
uint32_t calcFsCrc(const FsState &fs);
void streamFileToClient(const FileEntry &entry, const char *contentType);
bool fetchNextTask(DownloadTask &task);
bool ensureWiFiConnected();
bool parseHttpUrl(const String &url, String &hostOut, uint16_t &portOut, String &pathOut);
bool emptyTrash();
bool formatFilesystem();
void setupTriggerTest();
void handleTriggerTest();
void setupStatusLed();
void setStatusLedModeByState(const char *state);
void updateStatusLed();
bool setupI2SCapture();
bool armCaptureSlot();
void maybeArmCaptureSlot();
void releaseArmedCaptureSlot();
void beginFsMaintenance();
void endFsMaintenance();
void captureTaskRunner(void *parameter);
void finishCapture(bool success, const char *reason);
bool recordI2SToWavInFlash(uint32_t durationMs, String &deviceFileNameOut, uint32_t &bytesWrittenOut);
bool uploadFlashFileToServer(const String &deviceFileName, uint32_t startAddr, uint32_t fileSizeBytes, String &serverFileNameOut);
void recordUploadTaskRunner(void *parameter);
void recordFlashWriterTask(void *parameter);

FsState gFs{};
uint32_t gJedecId = 0;
bool gTimeSynced = false;
volatile bool gDownloadActive = false;
volatile bool gCaptureActive = false;
volatile bool gCaptureArming = false;
volatile bool gFsMaintenanceActive = false;
volatile uint32_t gPendingCaptureTriggers = 0;
volatile bool gAwaitingFirstI2SChunk = false;

I2SClass gI2S;
bool gI2SReady = false;
TaskHandle_t gCaptureTaskHandle = nullptr;

uint32_t gArmedCaptureStartAddr = 0;
uint32_t gArmedCaptureAllocatedBytes = 0;
bool gCaptureSlotArmed = false;

uint32_t gCaptureBytesWritten = 0;
uint32_t gCaptureTargetBytes = CAPTURE_MAX_BYTES;
uint32_t gCaptureTriggerCount = 0;
time_t gCaptureEpoch = 0;
String gCaptureFileName;
uint32_t gCaptureRecordStartUs = 0;
uint32_t gCaptureFirstFlashWriteUs = 0;

volatile uint32_t gLastTriggerIrqUs = 0;
volatile uint32_t gLastTriggerOutUs = 0;
volatile uint32_t gLastTriggerLatencyUs = 0;
volatile uint32_t gLastTriggerPulseStartUs = 0;
volatile uint32_t gLastCaptureReadyPulseStartUs = 0;
volatile uint32_t gLastFlashWritePulseStartUs = 0;
volatile uint32_t gTriggerCount = 0;
volatile bool gTriggerReportPending = false;
volatile bool gTriggerOutputHigh = false;
volatile bool gCaptureReadyOutputHigh = false;
volatile bool gFlashWriteOutputHigh = false;

char gDeviceState[20] = "BOOTING";
char gCurrentFile[FILE_NAME_LEN] = "";
char gCurrentTaskId[16] = "";
char gLastError[128] = "";
uint32_t gProgressBytes = 0;
uint32_t gProgressTotalBytes = 0;
uint32_t gLastHeartbeatMs = 0;
uint32_t gLastPollMs = 0;
uint32_t gLastWifiRetryMs = 0;

enum class StatusLedMode : uint8_t {
  Boot,
  Idle,
  Recording,
  Uploading,
  Downloading,
  Maintenance,
  Error,
  NoWiFi,
};

CRGB gStatusLed[1];
StatusLedMode gStatusLedMode = StatusLedMode::Boot;

struct RecordPipeChunk {
  uint8_t data[RECORD_PIPE_CHUNK_BYTES];
  size_t sizeBytes;
};

struct RecordPipeState {
  RecordPipeChunk chunks[RECORD_PIPE_CHUNK_COUNT];
  size_t writeIndex;
  size_t readIndex;
  size_t pendingCount;
  uint32_t startAddr;
  uint32_t flashBytesWritten;
  bool producerDone;
  bool writerDone;
  bool writerError;
  SemaphoreHandle_t mutex;
  SemaphoreHandle_t freeSlots;
  SemaphoreHandle_t readySlots;
};

RecordPipeState gRecordPipe{};

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  while (len--) {
    crc ^= *data++;
    for (uint8_t i = 0; i < 8; ++i) {
      crc = (crc >> 1) ^ (0xEDB88320UL & (-(int32_t)(crc & 1)));
    }
  }
  return ~crc;
}

void safeCopy(char *dst, size_t dstSize, const char *src) {
  if (dstSize == 0) {
    return;
  }
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  strncpy(dst, src, dstSize - 1);
  dst[dstSize - 1] = '\0';
}

String jsonEscape(const String &input) {
  String out;
  out.reserve(input.length() + 8);
  for (size_t i = 0; i < input.length(); ++i) {
    const char c = input[i];
    if (c == '\\' || c == '"') {
      out += '\\';
      out += c;
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else {
      out += c;
    }
  }
  return out;
}

void setDeviceState(const char *state, const char *currentFile = nullptr, const char *currentTaskId = nullptr, const char *errorText = nullptr) {
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  safeCopy(gDeviceState, sizeof(gDeviceState), state);
  if (currentFile != nullptr) {
    safeCopy(gCurrentFile, sizeof(gCurrentFile), currentFile);
  }
  if (currentTaskId != nullptr) {
    safeCopy(gCurrentTaskId, sizeof(gCurrentTaskId), currentTaskId);
  }
  if (errorText != nullptr) {
    safeCopy(gLastError, sizeof(gLastError), errorText);
  }
  xSemaphoreGive(gStateMutex);
  setStatusLedModeByState(state);
}

void setProgress(uint32_t doneBytes, uint32_t totalBytes) {
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  gProgressBytes = doneBytes;
  gProgressTotalBytes = totalBytes;
  xSemaphoreGive(gStateMutex);
}

void clearLastError() {
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  gLastError[0] = '\0';
  xSemaphoreGive(gStateMutex);
}

void setLastError(const char *errorText) {
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  safeCopy(gLastError, sizeof(gLastError), errorText);
  xSemaphoreGive(gStateMutex);
  gStatusLedMode = StatusLedMode::Error;
}

bool isStorageBusy() {
  return gDownloadActive || gCaptureActive || gFsMaintenanceActive;
}

void setupStatusLed() {
  FastLED.addLeds<WS2812, PIN_WS2812, GRB>(gStatusLed, 1);
  FastLED.setBrightness(WS2812_BRIGHTNESS);
  gStatusLed[0] = CRGB::Black;
  FastLED.show();
}

void setStatusLedModeByState(const char *state) {
  if (state == nullptr || state[0] == '\0') {
    gStatusLedMode = WiFi.status() == WL_CONNECTED ? StatusLedMode::Idle : StatusLedMode::NoWiFi;
    return;
  }
  if (strcmp(state, "BOOTING") == 0) {
    gStatusLedMode = StatusLedMode::Boot;
  } else if (strcmp(state, "RECORDING") == 0 || strcmp(state, "ARMING_CAPTURE") == 0) {
    gStatusLedMode = StatusLedMode::Recording;
  } else if (strcmp(state, "UPLOADING") == 0) {
    gStatusLedMode = StatusLedMode::Uploading;
  } else if (strcmp(state, "DOWNLOADING") == 0) {
    gStatusLedMode = StatusLedMode::Downloading;
  } else if (strcmp(state, "ERROR") == 0) {
    gStatusLedMode = StatusLedMode::Error;
  } else {
    gStatusLedMode = gFsMaintenanceActive ? StatusLedMode::Maintenance : (WiFi.status() == WL_CONNECTED ? StatusLedMode::Idle : StatusLedMode::NoWiFi);
  }
}

void updateStatusLed() {
  static uint32_t lastFrameMs = 0;
  static uint8_t phase = 0;
  const uint32_t nowMs = millis();
  if (nowMs - lastFrameMs < 40) {
    return;
  }
  lastFrameMs = nowMs;
  phase++;

  CRGB color = CRGB::Black;
  switch (gStatusLedMode) {
    case StatusLedMode::Boot:
      color = CRGB(0, 0, 64);
      break;
    case StatusLedMode::Idle:
      color = CRGB(0, 24, 4);
      break;
    case StatusLedMode::Recording:
      color = (phase % 16 < 8) ? CRGB(96, 0, 0) : CRGB(24, 0, 0);
      break;
    case StatusLedMode::Uploading:
      color = (phase % 16 < 8) ? CRGB(0, 48, 64) : CRGB(0, 8, 16);
      break;
    case StatusLedMode::Downloading:
      color = (phase % 16 < 8) ? CRGB(40, 0, 56) : CRGB(8, 0, 12);
      break;
    case StatusLedMode::Maintenance:
      color = (phase % 20 < 10) ? CRGB(72, 24, 0) : CRGB(18, 6, 0);
      break;
    case StatusLedMode::Error:
      color = (phase % 10 < 5) ? CRGB(96, 0, 0) : CRGB::Black;
      break;
    case StatusLedMode::NoWiFi:
      color = (phase % 20 < 10) ? CRGB(64, 48, 0) : CRGB(8, 6, 0);
      break;
  }
  gStatusLed[0] = color;
  FastLED.show();
}

void IRAM_ATTR onTriggerRisingEdge() {
  const uint32_t irqUs = static_cast<uint32_t>(esp_timer_get_time());
  static uint32_t lastAcceptedUs = 0;
  if (irqUs - lastAcceptedUs < TRIGGER_DEBOUNCE_US) {
    return;
  }
  lastAcceptedUs = irqUs;

  gpio_set_level(static_cast<gpio_num_t>(PIN_TRIGGER_OUT), 1);
  const uint32_t outUs = static_cast<uint32_t>(esp_timer_get_time());

  gLastTriggerIrqUs = irqUs;
  gLastTriggerOutUs = outUs;
  gLastTriggerLatencyUs = outUs - irqUs;
  gLastTriggerPulseStartUs = outUs;
  gTriggerCount += 1;
  gPendingCaptureTriggers += 1;
  gAwaitingFirstI2SChunk = true;
  gTriggerOutputHigh = true;
  gTriggerReportPending = true;
}

void w25Select() {
  digitalWrite(PIN_W25_CS, LOW);
}

void w25Deselect() {
  digitalWrite(PIN_W25_CS, HIGH);
}

uint8_t w25Transfer(uint8_t value) {
  return w25spi.transfer(value);
}

uint8_t w25ReadStatus1() {
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x05);
  const uint8_t status = w25Transfer(0xFF);
  w25Deselect();
  w25spi.endTransaction();
  return status;
}

void w25WaitWhileBusy() {
  while (w25ReadStatus1() & 0x01) {
    delay(1);
  }
}

void w25WriteEnable() {
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x06);
  w25Deselect();
  w25spi.endTransaction();
}

uint32_t w25ReadJedecId() {
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x9F);
  uint32_t id = 0;
  id |= (uint32_t)w25Transfer(0xFF) << 16;
  id |= (uint32_t)w25Transfer(0xFF) << 8;
  id |= (uint32_t)w25Transfer(0xFF);
  w25Deselect();
  w25spi.endTransaction();
  return id;
}

void w25ReadData(uint32_t addr, uint8_t *buffer, size_t len) {
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x03);
  w25Transfer((addr >> 16) & 0xFF);
  w25Transfer((addr >> 8) & 0xFF);
  w25Transfer(addr & 0xFF);
  for (size_t i = 0; i < len; ++i) {
    buffer[i] = w25Transfer(0xFF);
  }
  w25Deselect();
  w25spi.endTransaction();
}

void w25PageProgram(uint32_t addr, const uint8_t *data, size_t len) {
  if (len == 0 || len > W25_PAGE_SIZE) {
    return;
  }
  w25WriteEnable();
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x02);
  w25Transfer((addr >> 16) & 0xFF);
  w25Transfer((addr >> 8) & 0xFF);
  w25Transfer(addr & 0xFF);
  for (size_t i = 0; i < len; ++i) {
    w25Transfer(data[i]);
  }
  w25Deselect();
  w25spi.endTransaction();
  w25WaitWhileBusy();
}

void w25SectorErase(uint32_t addr) {
  w25WriteEnable();
  w25spi.beginTransaction(w25SpiSettings);
  w25Select();
  w25Transfer(0x20);
  w25Transfer((addr >> 16) & 0xFF);
  w25Transfer((addr >> 8) & 0xFF);
  w25Transfer(addr & 0xFF);
  w25Deselect();
  w25spi.endTransaction();
  w25WaitWhileBusy();
}

bool w25WriteBytes(uint32_t addr, const uint8_t *data, size_t len) {
  while (len > 0) {
    const size_t pageOffset = addr % W25_PAGE_SIZE;
    const size_t chunk = min(len, static_cast<size_t>(W25_PAGE_SIZE - pageOffset));
    w25PageProgram(addr, data, chunk);
    addr += chunk;
    data += chunk;
    len -= chunk;
  }
  return true;
}

void w25EraseRange(uint32_t startAddr, uint32_t length) {
  const uint32_t eraseStart = startAddr & ~(W25_SECTOR_SIZE - 1);
  const uint32_t eraseEnd = (startAddr + length + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  for (uint32_t addr = eraseStart; addr < eraseEnd; addr += W25_SECTOR_SIZE) {
    w25SectorErase(addr);
  }
}

uint32_t calcFsCrc(const FsState &fs) {
  return embedded_flash_fs::crc32OfState(fs, crc32_update);
}

bool saveFs() {
  FsState copy = gFs;
  copy.header.crc32 = calcFsCrc(copy);
  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  w25SectorErase(FS_META_ADDR);
  const bool ok = w25WriteBytes(FS_META_ADDR, reinterpret_cast<const uint8_t *>(&copy), sizeof(copy));
  xSemaphoreGive(gFlashMutex);
  return ok;
}

void initEmptyFs() {
  embedded_flash_fs::initEmpty(gFs, FS_MAGIC, FS_VERSION, FS_DATA_ADDR);
}

bool loadFs() {
  FsState temp{};
  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  w25ReadData(FS_META_ADDR, reinterpret_cast<uint8_t *>(&temp), sizeof(temp));
  xSemaphoreGive(gFlashMutex);

  if (!embedded_flash_fs::validateState(temp, FS_MAGIC, FS_VERSION, crc32_update)) {
    initEmptyFs();
    return saveFs();
  }

  gFs = temp;
  return true;
}

int findFreeEntryIndex() {
  return embedded_flash_fs::findReusableSlot(gFs);
}

int findFileIndexByName(const String &name) {
  return embedded_flash_fs::findByName(gFs, name, false);
}

uint32_t nextFreeDataAddr() {
  return embedded_flash_fs::nextWriteAddr(gFs, FS_DATA_ADDR, W25_PAGE_SIZE);
}

uint32_t bytesUsed() {
  return embedded_flash_fs::bytesLive(gFs);
}

uint32_t bytesReclaimable() {
  return embedded_flash_fs::bytesReclaimable(gFs);
}

uint32_t bytesReusable() {
  return embedded_flash_fs::bytesReusable(gFs);
}

uint32_t bytesFreeContiguous() {
  const uint32_t nextAddr = nextFreeDataAddr();
  if (nextAddr >= W25_TOTAL_BYTES) {
    return 0;
  }
  return W25_TOTAL_BYTES - nextAddr;
}

uint32_t fileCount() {
  return embedded_flash_fs::activeCount(gFs);
}

String extensionFromName(const String &name) {
  const int dotPos = name.lastIndexOf('.');
  if (dotPos < 0 || dotPos >= static_cast<int>(name.length()) - 1) {
    return "";
  }
  String ext = name.substring(dotPos + 1);
  ext.toLowerCase();
  return ext;
}

uint8_t detectFileFormat(const String &name) {
  const String ext = extensionFromName(name);
  if (ext == "wav") {
    return FILE_FORMAT_WAV;
  }
  return FILE_FORMAT_RAW;
}

String sanitizeBaseName(const String &sourceName) {
  String base = sourceName;
  const int dotPos = base.lastIndexOf('.');
  if (dotPos > 0) {
    base = base.substring(0, dotPos);
  }
  for (size_t i = 0; i < base.length(); ++i) {
    const char c = base[i];
    if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
      base.setCharAt(i, '_');
    }
  }
  if (base.length() == 0) {
    base = "audio";
  }
  if (base.length() > MAX_BASE_NAME_LEN) {
    base = base.substring(0, MAX_BASE_NAME_LEN);
  }
  return base;
}

bool syncNetworkTime() {
  configTime(UTC8_OFFSET_SECONDS, 0, "pool.ntp.org", "ntp1.aliyun.com", "time.cloudflare.com");
  struct tm timeinfo {};
  for (int i = 0; i < 20; ++i) {
    if (getLocalTime(&timeinfo, 500)) {
      gTimeSynced = true;
      return true;
    }
    delay(250);
  }
  return false;
}

time_t currentLocalEpoch() {
  time_t nowValue = 0;
  time(&nowValue);
  return nowValue;
}

bool hasValidLocalTime() {
  return currentLocalEpoch() >= 1700000000;
}

String formatLocalDateTime(time_t epochValue) {
  if (epochValue <= 0) {
    return "-";
  }
  struct tm timeinfo {};
  if (!localtime_r(&epochValue, &timeinfo)) {
    return "-";
  }
  char buffer[32];
  strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &timeinfo);
  return String(buffer);
}

String makeTimestampPrefix(time_t epochValue) {
  struct tm timeinfo {};
  if (!localtime_r(&epochValue, &timeinfo)) {
    return "19700101_000000";
  }
  char buffer[20];
  strftime(buffer, sizeof(buffer), "%Y%m%d_%H%M%S", &timeinfo);
  return String(buffer);
}

String makeDeviceFileName(const String &assetName, uint32_t triggerCount, time_t epochValue) {
  const String ext = extensionFromName(assetName);
  const String base = sanitizeBaseName(assetName);
  char suffix[16];
  snprintf(suffix, sizeof(suffix), "T%04lu", static_cast<unsigned long>(triggerCount));
  String result = makeTimestampPrefix(epochValue) + "_" + String(suffix) + "_" + base;
  if (ext.length() > 0) {
    result += ".";
    result += ext;
  }
  return result;
}

void fillWavHeader(uint8_t *header, uint32_t sampleRate, uint16_t bitsPerSample, uint16_t channels, uint32_t dataBytes) {
  const uint32_t byteRate = sampleRate * channels * (bitsPerSample / 8);
  const uint16_t blockAlign = channels * (bitsPerSample / 8);
  const uint32_t riffSize = 36 + dataBytes;
  memcpy(header + 0, "RIFF", 4);
  header[4] = static_cast<uint8_t>(riffSize & 0xFF);
  header[5] = static_cast<uint8_t>((riffSize >> 8) & 0xFF);
  header[6] = static_cast<uint8_t>((riffSize >> 16) & 0xFF);
  header[7] = static_cast<uint8_t>((riffSize >> 24) & 0xFF);
  memcpy(header + 8, "WAVEfmt ", 8);
  header[16] = 16;
  header[17] = 0;
  header[18] = 0;
  header[19] = 0;
  header[20] = 1;
  header[21] = 0;
  header[22] = static_cast<uint8_t>(channels & 0xFF);
  header[23] = static_cast<uint8_t>((channels >> 8) & 0xFF);
  header[24] = static_cast<uint8_t>(sampleRate & 0xFF);
  header[25] = static_cast<uint8_t>((sampleRate >> 8) & 0xFF);
  header[26] = static_cast<uint8_t>((sampleRate >> 16) & 0xFF);
  header[27] = static_cast<uint8_t>((sampleRate >> 24) & 0xFF);
  header[28] = static_cast<uint8_t>(byteRate & 0xFF);
  header[29] = static_cast<uint8_t>((byteRate >> 8) & 0xFF);
  header[30] = static_cast<uint8_t>((byteRate >> 16) & 0xFF);
  header[31] = static_cast<uint8_t>((byteRate >> 24) & 0xFF);
  header[32] = static_cast<uint8_t>(blockAlign & 0xFF);
  header[33] = static_cast<uint8_t>((blockAlign >> 8) & 0xFF);
  header[34] = static_cast<uint8_t>(bitsPerSample & 0xFF);
  header[35] = static_cast<uint8_t>((bitsPerSample >> 8) & 0xFF);
  memcpy(header + 36, "data", 4);
  header[40] = static_cast<uint8_t>(dataBytes & 0xFF);
  header[41] = static_cast<uint8_t>((dataBytes >> 8) & 0xFF);
  header[42] = static_cast<uint8_t>((dataBytes >> 16) & 0xFF);
  header[43] = static_cast<uint8_t>((dataBytes >> 24) & 0xFF);
}

bool addFileEntry(const String &name, uint32_t startAddr, uint32_t sizeBytes, uint32_t createdEpoch, uint32_t triggerCount, uint8_t format) {
  const uint32_t allocatedBytes = (sizeBytes + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  const int idx = embedded_flash_fs::beginWrite(gFs, name, startAddr, sizeBytes, allocatedBytes, createdEpoch, triggerCount, format);
  if (idx < 0) {
    return false;
  }
  embedded_flash_fs::commitWrite(gFs, idx, sizeBytes, startAddr + allocatedBytes);
  return saveFs();
}

int stageFileEntry(const String &name, uint32_t startAddr, uint32_t sizeBytes, uint32_t allocatedBytes, uint32_t createdEpoch, uint32_t triggerCount, uint8_t format) {
  const int idx = embedded_flash_fs::beginWrite(gFs, name, startAddr, sizeBytes, allocatedBytes, createdEpoch, triggerCount, format);
  if (idx < 0) {
    return -1;
  }
  if (!saveFs()) {
    embedded_flash_fs::abortWrite(gFs, idx);
    return -1;
  }
  return idx;
}

bool commitFileEntry(int idx, uint32_t sizeBytes, uint32_t startAddr) {
  embedded_flash_fs::commitWrite(gFs, idx, sizeBytes, startAddr + gFs.entries[idx].allocatedBytes);
  return saveFs();
}

void abortFileEntry(int idx) {
  embedded_flash_fs::abortWrite(gFs, idx);
  saveFs();
}

bool deleteFileEntry(const String &name) {
  if (!embedded_flash_fs::markDeletedByName(gFs, name, static_cast<uint32_t>(currentLocalEpoch()))) {
    return false;
  }
  return saveFs();
}

bool emptyTrash() {
  if (gDownloadActive || gCaptureActive) {
    return false;
  }
  beginFsMaintenance();
  for (size_t i = 0; i < MAX_FREE_EXTENTS; ++i) {
    const auto &extent = gFs.freeExtents[i];
    if (extent.lengthBytes == 0) {
      continue;
    }
    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    w25EraseRange(extent.startAddr, extent.lengthBytes);
    xSemaphoreGive(gFlashMutex);
  }
  const uint32_t purged = embedded_flash_fs::purgeDeletedEntries(gFs);
  const bool ok = purged == 0 ? true : saveFs();
  endFsMaintenance();
  return ok;
}

bool formatFilesystem() {
  if (gDownloadActive || gCaptureActive) {
    return false;
  }
  beginFsMaintenance();
  initEmptyFs();
  gFs.header.bootCount += 1;
  const bool ok = saveFs();
  endFsMaintenance();
  return ok;
}

void setupTriggerTest() {
  pinMode(PIN_TRIGGER_IN, INPUT_PULLDOWN);
  pinMode(PIN_TRIGGER_OUT, OUTPUT);
  pinMode(PIN_CAPTURE_READY_OUT, OUTPUT);
  pinMode(PIN_FLASH_WRITE_OUT, OUTPUT);
  digitalWrite(PIN_TRIGGER_OUT, LOW);
  digitalWrite(PIN_CAPTURE_READY_OUT, LOW);
  digitalWrite(PIN_FLASH_WRITE_OUT, LOW);
  attachInterrupt(digitalPinToInterrupt(PIN_TRIGGER_IN), onTriggerRisingEdge, RISING);
}

void handleTriggerTest() {
  if (gTriggerOutputHigh) {
    const uint32_t nowUs = static_cast<uint32_t>(esp_timer_get_time());
    if (nowUs - gLastTriggerPulseStartUs >= TRIGGER_OUTPUT_PULSE_US) {
      gpio_set_level(static_cast<gpio_num_t>(PIN_TRIGGER_OUT), 0);
      gTriggerOutputHigh = false;
    }
  }
  if (gCaptureReadyOutputHigh) {
    const uint32_t nowUs = static_cast<uint32_t>(esp_timer_get_time());
    if (nowUs - gLastCaptureReadyPulseStartUs >= CAPTURE_READY_OUTPUT_PULSE_US) {
      gpio_set_level(static_cast<gpio_num_t>(PIN_CAPTURE_READY_OUT), 0);
      gCaptureReadyOutputHigh = false;
    }
  }
  if (gFlashWriteOutputHigh) {
    const uint32_t nowUs = static_cast<uint32_t>(esp_timer_get_time());
    if (nowUs - gLastFlashWritePulseStartUs >= FLASH_WRITE_OUTPUT_PULSE_US) {
      gpio_set_level(static_cast<gpio_num_t>(PIN_FLASH_WRITE_OUT), 0);
      gFlashWriteOutputHigh = false;
    }
  }

  if (gTriggerReportPending) {
    noInterrupts();
    const uint32_t irqUs = gLastTriggerIrqUs;
    const uint32_t outUs = gLastTriggerOutUs;
    const uint32_t latencyUs = gLastTriggerLatencyUs;
    const uint32_t triggerCount = gTriggerCount;
    const uint32_t pendingTriggers = gPendingCaptureTriggers;
    gTriggerReportPending = false;
    interrupts();

    Serial.print("[trigger] rising_edge_detected, count=");
    Serial.print(triggerCount);
    Serial.print(", irq_us=");
    Serial.print(irqUs);
    Serial.print(", out_high_us=");
    Serial.print(outUs);
    Serial.print(", latency_us=");
    Serial.print(latencyUs);
    Serial.print(", latency_ms=");
    Serial.println(latencyUs / 1000.0f, 3);

    Serial.print("[trigger] pending_capture_triggers=");
    Serial.println(pendingTriggers);
  }
}

bool setupI2SCapture() {
  gI2S.setPins(PIN_I2S_BCLK, PIN_I2S_WS, -1, PIN_I2S_DIN);
  if (!gI2S.begin(I2S_MODE_STD, CAPTURE_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.printf("I2S begin failed, err=%d\n", gI2S.lastError());
    return false;
  }
  if (!gI2S.configureRX(CAPTURE_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_RX_TRANSFORM_32_TO_16)) {
    Serial.printf("I2S RX configure failed, err=%d\n", gI2S.lastError());
    gI2S.end();
    return false;
  }
  return true;
}

bool armCaptureSlot() {
  if (gCaptureSlotArmed || gCaptureArming || gCaptureActive) {
    return gCaptureSlotArmed;
  }

  const uint32_t allocatedBytes = (CAPTURE_MAX_BYTES + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  uint32_t startAddr = 0;
  gCaptureArming = true;
  setDeviceState("ARMING_CAPTURE", "", "", "");

  const bool reusedExtent = embedded_flash_fs::allocateExtent(gFs, allocatedBytes, startAddr);
  if (!reusedExtent) {
    startAddr = (nextFreeDataAddr() + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  }
  if (startAddr + allocatedBytes > W25_TOTAL_BYTES) {
    gCaptureArming = false;
    setDeviceState("IDLE", "", "", "");
    setLastError("capture space full");
    return false;
  }

  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  w25EraseRange(startAddr, allocatedBytes);
  xSemaphoreGive(gFlashMutex);

  gArmedCaptureStartAddr = startAddr;
  gArmedCaptureAllocatedBytes = allocatedBytes;
  gCaptureSlotArmed = true;
  gCaptureArming = false;
  setDeviceState("IDLE", "", "", "");
  return true;
}

void maybeArmCaptureSlot() {
  if (!gI2SReady || gFsMaintenanceActive || gDownloadActive || gCaptureActive || gCaptureArming || gCaptureSlotArmed) {
    return;
  }
  armCaptureSlot();
}

void releaseArmedCaptureSlot() {
  if (!gCaptureSlotArmed || gArmedCaptureAllocatedBytes == 0) {
    gCaptureSlotArmed = false;
    gArmedCaptureStartAddr = 0;
    gArmedCaptureAllocatedBytes = 0;
    return;
  }
  embedded_flash_fs::addFreeExtent(gFs, gArmedCaptureStartAddr, gArmedCaptureAllocatedBytes);
  saveFs();
  gCaptureSlotArmed = false;
  gArmedCaptureStartAddr = 0;
  gArmedCaptureAllocatedBytes = 0;
}

void beginFsMaintenance() {
  gFsMaintenanceActive = true;
  gCaptureArming = false;
  gStatusLedMode = StatusLedMode::Maintenance;
  if (gCaptureSlotArmed) {
    releaseArmedCaptureSlot();
  }
}

void endFsMaintenance() {
  gFsMaintenanceActive = false;
  setStatusLedModeByState(gDeviceState);
}

void finishCapture(bool success, const char *reason) {
  const uint32_t bytesWritten = gCaptureBytesWritten;
  const String fileName = gCaptureFileName;

  if (success && bytesWritten > 0) {
    const int stagedIndex = stageFileEntry(fileName, gArmedCaptureStartAddr, bytesWritten, gArmedCaptureAllocatedBytes, static_cast<uint32_t>(gCaptureEpoch),
                                           gCaptureTriggerCount, FILE_FORMAT_RAW);
    if (stagedIndex >= 0 && commitFileEntry(stagedIndex, bytesWritten, gArmedCaptureStartAddr)) {
      if (gCaptureFirstFlashWriteUs > 0 && gCaptureRecordStartUs > 0) {
        Serial.printf("[capture] file=%s, bytes=%lu, first_flash_latency_us=%lu\n", fileName.c_str(), static_cast<unsigned long>(bytesWritten),
                      static_cast<unsigned long>(gCaptureFirstFlashWriteUs - gCaptureRecordStartUs));
      }
      Serial.printf("[capture] complete, file=%s, bytes=%lu\n", fileName.c_str(), static_cast<unsigned long>(bytesWritten));
      setDeviceState("IDLE", fileName.c_str(), "", "");
      setProgress(0, 0);
    } else {
      embedded_flash_fs::addFreeExtent(gFs, gArmedCaptureStartAddr, gArmedCaptureAllocatedBytes);
      saveFs();
      Serial.printf("[capture] failed: metadata save failed, file=%s\n", fileName.c_str());
      setDeviceState("ERROR", fileName.c_str(), "", "capture metadata failed");
      setLastError("capture metadata failed");
    }
  } else {
    embedded_flash_fs::addFreeExtent(gFs, gArmedCaptureStartAddr, gArmedCaptureAllocatedBytes);
    saveFs();
    Serial.printf("[capture] aborted: %s\n", reason ? reason : "unknown");
    if (reason != nullptr && reason[0] != '\0') {
      setLastError(reason);
    }
    setDeviceState("IDLE", "", "", reason ? reason : "");
    setProgress(0, 0);
  }

  gCaptureActive = false;
  gCaptureSlotArmed = false;
  gArmedCaptureStartAddr = 0;
  gArmedCaptureAllocatedBytes = 0;
  gCaptureBytesWritten = 0;
  gCaptureTriggerCount = 0;
  gCaptureEpoch = 0;
  gCaptureFileName = "";
  gCaptureRecordStartUs = 0;
  gCaptureFirstFlashWriteUs = 0;
  gAwaitingFirstI2SChunk = false;
}

void captureTaskRunner(void *parameter) {
  static uint8_t sampleBuffer[CAPTURE_READ_BYTES];

  while (true) {
    if (!gI2SReady) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    const size_t bytesRead = gI2S.readBytes(reinterpret_cast<char *>(sampleBuffer), sizeof(sampleBuffer));
    const uint32_t chunkReadyUs = static_cast<uint32_t>(esp_timer_get_time());
    if (bytesRead == 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }

    if (gAwaitingFirstI2SChunk) {
      gpio_set_level(static_cast<gpio_num_t>(PIN_CAPTURE_READY_OUT), 1);
      gLastCaptureReadyPulseStartUs = chunkReadyUs;
      gCaptureReadyOutputHigh = true;
      gAwaitingFirstI2SChunk = false;
      Serial.printf("[capture] first_i2s_chunk_ready, bytes=%u, trigger_to_first_i2s_us=%lu\n", static_cast<unsigned>(bytesRead),
                    static_cast<unsigned long>(gLastCaptureReadyPulseStartUs - gLastTriggerIrqUs));
    }

    if (gPendingCaptureTriggers > 0 && !gCaptureActive) {
      if (gDownloadActive) {
        noInterrupts();
        if (gPendingCaptureTriggers > 0) {
          gPendingCaptureTriggers -= 1;
        }
        interrupts();
        setLastError("capture blocked by download");
        Serial.println("[capture] trigger ignored: download active");
      } else if ((!gTimeSynced || !hasValidLocalTime()) && (!ensureWiFiConnected() || !syncNetworkTime())) {
        noInterrupts();
        if (gPendingCaptureTriggers > 0) {
          gPendingCaptureTriggers -= 1;
        }
        interrupts();
        setLastError("capture time not synced");
        Serial.println("[capture] trigger ignored: time not synced");
      } else if (!gCaptureSlotArmed && !armCaptureSlot()) {
        noInterrupts();
        if (gPendingCaptureTriggers > 0) {
          gPendingCaptureTriggers -= 1;
        }
        interrupts();
        Serial.println("[capture] trigger ignored: no armed flash slot");
      } else if (gCaptureSlotArmed) {
        noInterrupts();
        if (gPendingCaptureTriggers > 0) {
          gPendingCaptureTriggers -= 1;
        }
        interrupts();
        gCaptureActive = true;
        gCaptureBytesWritten = 0;
        gCaptureTriggerCount = gFs.header.nextTriggerCount;
        gCaptureEpoch = currentLocalEpoch();
        gCaptureFileName = makeDeviceFileName("inmp441.raw", gCaptureTriggerCount, gCaptureEpoch);
        gCaptureRecordStartUs = chunkReadyUs;
        gCaptureFirstFlashWriteUs = 0;
        Serial.printf("[capture] start, file=%s, target_bytes=%lu\n", gCaptureFileName.c_str(), static_cast<unsigned long>(gCaptureTargetBytes));
        Serial.printf("[capture] trigger_to_capture_start_us=%lu\n", static_cast<unsigned long>(gCaptureRecordStartUs - gLastTriggerIrqUs));
        setDeviceState("RECORDING", gCaptureFileName.c_str(), "", "");
        setProgress(0, gCaptureTargetBytes);
      }
    }

    if (!gCaptureActive) {
      continue;
    }

    const uint32_t remaining = gCaptureTargetBytes - gCaptureBytesWritten;
    const size_t chunk = min(bytesRead, static_cast<size_t>(remaining));
    if (chunk == 0) {
      finishCapture(true, "capture complete");
      continue;
    }

    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    if (gCaptureBytesWritten == 0) {
      gpio_set_level(static_cast<gpio_num_t>(PIN_FLASH_WRITE_OUT), 1);
      gLastFlashWritePulseStartUs = static_cast<uint32_t>(esp_timer_get_time());
      gFlashWriteOutputHigh = true;
      Serial.printf("[capture] first_flash_write_begin, addr=0x%06lX, chunk=%u\n", static_cast<unsigned long>(gArmedCaptureStartAddr),
                    static_cast<unsigned>(chunk));
    }
    w25WriteBytes(gArmedCaptureStartAddr + gCaptureBytesWritten, sampleBuffer, chunk);
    xSemaphoreGive(gFlashMutex);

    if (gCaptureFirstFlashWriteUs == 0) {
      gCaptureFirstFlashWriteUs = static_cast<uint32_t>(esp_timer_get_time());
      Serial.printf("[capture] trigger_to_record_us=%lu, trigger_to_first_flash_us=%lu\n",
                    static_cast<unsigned long>(gCaptureRecordStartUs - gLastTriggerIrqUs),
                    static_cast<unsigned long>(gCaptureFirstFlashWriteUs - gLastTriggerIrqUs));
    }

    gCaptureBytesWritten += static_cast<uint32_t>(chunk);
    setProgress(gCaptureBytesWritten, gCaptureTargetBytes);

    if (gCaptureBytesWritten >= gCaptureTargetBytes) {
      finishCapture(true, "capture complete");
    }
  }
}

size_t collectSortedFileIndices(int *indices, size_t maxCount) {
  return embedded_flash_fs::collectSortedActiveIndices(gFs, indices, maxCount);
}

String buildStatusJson() {
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  const String state = gDeviceState;
  const String currentFile = gCurrentFile;
  const String currentTaskId = gCurrentTaskId;
  const String lastError = gLastError;
  const uint32_t progress = gProgressBytes;
  const uint32_t total = gProgressTotalBytes;
  xSemaphoreGive(gStateMutex);

  String json = "{";
  json += "\"device_id\":\"" + jsonEscape(DEVICE_ID) + "\",";
  json += "\"state\":\"" + jsonEscape(state) + "\",";
  json += "\"current_file\":\"" + jsonEscape(currentFile) + "\",";
  json += "\"current_task_id\":\"" + jsonEscape(currentTaskId) + "\",";
  json += "\"last_error\":\"" + jsonEscape(lastError) + "\",";
  json += "\"progress\":" + String(progress) + ",";
  json += "\"progress_total\":" + String(total) + ",";
  json += "\"file_count\":" + String(fileCount()) + ",";
  json += "\"fs_revision\":" + String(gFs.header.fsRevision) + ",";
  json += "\"used_bytes\":" + String(bytesUsed()) + ",";
  json += "\"free_bytes\":" + String(bytesFreeContiguous()) + ",";
  json += "\"reclaimable_bytes\":" + String(bytesReclaimable()) + ",";
  json += "\"reusable_bytes\":" + String(bytesReusable()) + ",";
  json += "\"capture_armed\":" + String(gCaptureSlotArmed ? "true" : "false") + ",";
  json += "\"capture_active\":" + String(gCaptureActive ? "true" : "false") + ",";
  json += "\"capture_target_bytes\":" + String(gCaptureTargetBytes) + ",";
  json += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"http_port\":" + String(DEVICE_HTTP_PORT) + ",";
  json += "\"boot_count\":" + String(gFs.header.bootCount) + ",";
  json += "\"jedec_id\":\"0x" + String(gJedecId, HEX) + "\"";
  json += "}";
  return json;
}

String buildFilesJson() {
  int indices[MAX_FILES];
  const size_t count = collectSortedFileIndices(indices, MAX_FILES);
  String json = "{\"revision\":";
  json += String(gFs.header.fsRevision);
  json += ",\"files\":[";
  for (size_t i = 0; i < count; ++i) {
    const FileEntry &entry = gFs.entries[indices[i]];
    if (i > 0) {
      json += ",";
    }
    json += "{";
    json += "\"name\":\"" + jsonEscape(String(entry.name)) + "\",";
    json += "\"size_bytes\":" + String(entry.sizeBytes) + ",";
    json += "\"created_epoch\":" + String(entry.createdEpoch) + ",";
    json += "\"created_local\":\"" + jsonEscape(formatLocalDateTime(entry.createdEpoch)) + "\",";
    json += "\"trigger_count\":" + String(entry.triggerCount) + ",";
    json += "\"format\":\"" + String(entry.format == FILE_FORMAT_WAV ? "wav" : "raw") + "\"";
    json += "}";
  }
  json += "]}";
  return json;
}

void handleApiStatus() {
  httpServer.send(200, "application/json", buildStatusJson());
}

void handleApiFiles() {
  httpServer.send(200, "application/json", buildFilesJson());
}

void streamFileToClient(const FileEntry &entry, const char *contentType) {
  WiFiClient client = httpServer.client();
  httpServer.setContentLength(entry.sizeBytes);
  httpServer.sendHeader("Content-Disposition", "attachment; filename=\"" + String(entry.name) + "\"");
  httpServer.send(200, contentType, "");

  uint8_t buffer[512];
  uint32_t remaining = entry.sizeBytes;
  uint32_t addr = entry.startAddr;

  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  while (remaining > 0) {
    const size_t chunk = min(static_cast<size_t>(sizeof(buffer)), static_cast<size_t>(remaining));
    w25ReadData(addr, buffer, chunk);
    client.write(buffer, chunk);
    addr += chunk;
    remaining -= chunk;
  }
  xSemaphoreGive(gFlashMutex);
}

void handleApiFileDownload() {
  if (isStorageBusy()) {
    httpServer.send(423, "application/json", "{\"error\":\"storage busy\"}");
    return;
  }
  const String name = httpServer.arg("name");
  const int idx = findFileIndexByName(name);
  if (idx < 0) {
    httpServer.send(404, "application/json", "{\"error\":\"file not found\"}");
    return;
  }
  const FileEntry &entry = gFs.entries[idx];
  streamFileToClient(entry, entry.format == FILE_FORMAT_WAV ? "audio/wav" : "application/octet-stream");
}

void handleApiFileDelete() {
  if (isStorageBusy()) {
    httpServer.send(423, "application/json", "{\"error\":\"storage busy\"}");
    return;
  }
  const String name = httpServer.arg("name");
  if (name.length() == 0) {
    httpServer.send(400, "application/json", "{\"error\":\"missing name\"}");
    return;
  }
  if (!deleteFileEntry(name)) {
    httpServer.send(404, "application/json", "{\"error\":\"file not found\"}");
    return;
  }
  httpServer.send(200, "application/json", "{\"ok\":true}");
}

void handleApiFsEmptyTrash() {
  if (isStorageBusy()) {
    httpServer.send(423, "application/json", "{\"error\":\"storage busy\"}");
    return;
  }
  if (!emptyTrash()) {
    httpServer.send(500, "application/json", "{\"error\":\"empty trash failed\"}");
    return;
  }
  httpServer.send(200, "application/json", "{\"ok\":true,\"action\":\"empty_trash\"}");
}

void handleApiFsFormat() {
  if (isStorageBusy()) {
    httpServer.send(423, "application/json", "{\"error\":\"storage busy\"}");
    return;
  }
  if (!formatFilesystem()) {
    httpServer.send(500, "application/json", "{\"error\":\"format failed\"}");
    return;
  }
  setDeviceState("IDLE", "", "", "");
  setProgress(0, 0);
  httpServer.send(200, "application/json", "{\"ok\":true,\"action\":\"format\"}");
}

String getValueByKey(const String &text, const String &key) {
  const String pattern = key + "=";
  const int start = text.indexOf(pattern);
  if (start < 0) {
    return "";
  }
  const int valueStart = start + pattern.length();
  int end = text.indexOf('\n', valueStart);
  if (end < 0) {
    end = text.length();
  }
  String value = text.substring(valueStart, end);
  value.trim();
  return value;
}

bool parseHttpUrl(const String &url, String &hostOut, uint16_t &portOut, String &pathOut) {
  String work = url;
  if (work.startsWith("http://")) {
    work = work.substring(7);
  }
  const int slashPos = work.indexOf('/');
  String hostPort = slashPos >= 0 ? work.substring(0, slashPos) : work;
  pathOut = slashPos >= 0 ? work.substring(slashPos) : "/";
  const int colonPos = hostPort.indexOf(':');
  if (colonPos >= 0) {
    hostOut = hostPort.substring(0, colonPos);
    portOut = static_cast<uint16_t>(hostPort.substring(colonPos + 1).toInt());
  } else {
    hostOut = hostPort;
    portOut = 80;
  }
  hostOut.trim();
  pathOut.trim();
  if (pathOut.length() == 0) {
    pathOut = "/";
  }
  return hostOut.length() > 0 && portOut > 0;
}

bool connectToWiFi() {
  if (strcmp(WIFI_SSID, "YOUR_WIFI_SSID") == 0) {
    Serial.println("WiFi not configured.");
    return false;
  }
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting WiFi");
  const uint32_t startMs = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startMs < WIFI_CONNECT_TIMEOUT_MS) {
    Serial.print(".");
    delay(500);
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi connect failed.");
    return false;
  }

  Serial.print("WiFi connected: ");
  Serial.println(WiFi.localIP());
  return true;
}

bool ensureWiFiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }
  if (millis() - gLastWifiRetryMs < WIFI_RETRY_INTERVAL_MS) {
    return false;
  }
  gLastWifiRetryMs = millis();
  return connectToWiFi();
}

bool postJson(const String &url, const String &payload, String *responseBody = nullptr) {
  HTTPClient http;
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  const int code = http.POST(payload);
  if (responseBody != nullptr) {
    *responseBody = http.getString();
  }
  http.end();
  return code > 0 && code < 400;
}

void sendHeartbeat() {
  if (!ensureWiFiConnected()) {
    return;
  }

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  const String state = gDeviceState;
  const String currentFile = gCurrentFile;
  const String currentTaskId = gCurrentTaskId;
  const String lastError = gLastError;
  const uint32_t progress = gProgressBytes;
  const uint32_t total = gProgressTotalBytes;
  xSemaphoreGive(gStateMutex);

  String payload = "{";
  payload += "\"device_id\":\"" + jsonEscape(DEVICE_ID) + "\",";
  payload += "\"state\":\"" + jsonEscape(state) + "\",";
  payload += "\"current_file\":\"" + jsonEscape(currentFile) + "\",";
  payload += "\"current_task_id\":\"" + jsonEscape(currentTaskId) + "\",";
  payload += "\"last_error\":\"" + jsonEscape(lastError) + "\",";
  payload += "\"progress\":" + String(progress) + ",";
  payload += "\"progress_total\":" + String(total) + ",";
  payload += "\"boot_count\":" + String(gFs.header.bootCount) + ",";
  payload += "\"fs_revision\":" + String(gFs.header.fsRevision) + ",";
  payload += "\"free_bytes\":" + String(bytesFreeContiguous()) + ",";
  payload += "\"reclaimable_bytes\":" + String(bytesReclaimable()) + ",";
  payload += "\"reusable_bytes\":" + String(bytesReusable()) + ",";
  payload += "\"used_bytes\":" + String(bytesUsed()) + ",";
  payload += "\"file_count\":" + String(fileCount()) + ",";
  payload += "\"capture_armed\":" + String(gCaptureSlotArmed ? "true" : "false") + ",";
  payload += "\"capture_active\":" + String(gCaptureActive ? "true" : "false") + ",";
  payload += "\"http_port\":" + String(DEVICE_HTTP_PORT) + ",";
  payload += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  payload += "\"jedec_id\":\"0x" + String(gJedecId, HEX) + "\"";
  payload += "}";

  const String url = String(SERVER_BASE_URL) + "/api/device/heartbeat";
  String response;
  if (!postJson(url, payload, &response)) {
    setLastError("heartbeat failed");
  }
}

bool fetchNextTask(DownloadTask &task) {
  HTTPClient http;
  const String url = String(SERVER_BASE_URL) + "/api/device/" + DEVICE_ID + "/next-task";
  http.begin(url);
  const int code = http.GET();
  if (code <= 0 || code >= 400) {
    http.end();
    return false;
  }
  const String body = http.getString();
  http.end();

  if (getValueByKey(body, "status") != "ok") {
    return false;
  }

  memset(&task, 0, sizeof(task));
  task.taskId = static_cast<uint32_t>(getValueByKey(body, "task_id").toInt());
  task.durationMs = static_cast<uint32_t>(getValueByKey(body, "duration_ms").toInt());
  safeCopy(task.taskType, sizeof(task.taskType), getValueByKey(body, "task_type").c_str());
  safeCopy(task.assetName, sizeof(task.assetName), getValueByKey(body, "asset_name").c_str());
  safeCopy(task.assetUrl, sizeof(task.assetUrl), getValueByKey(body, "asset_url").c_str());
  if (task.taskId == 0 || strlen(task.taskType) == 0) {
    return false;
  }
  if (strcmp(task.taskType, "download_asset") == 0) {
    return strlen(task.assetUrl) > 0;
  }
  if (strcmp(task.taskType, "record_upload") == 0) {
    if (task.durationMs == 0) {
      task.durationMs = CAPTURE_DURATION_MS;
    }
    return true;
  }
  return false;
}

void reportTaskComplete(uint32_t taskId, const char *status, const char *resultText, const char *deviceFileName, uint32_t bytesWritten, const char *serverFileName = nullptr) {
  if (!ensureWiFiConnected()) {
    return;
  }
  String payload = "{";
  payload += "\"device_id\":\"" + jsonEscape(DEVICE_ID) + "\",";
  payload += "\"task_id\":" + String(taskId) + ",";
  payload += "\"status\":\"" + jsonEscape(status) + "\",";
  payload += "\"result\":\"" + jsonEscape(resultText ? resultText : "") + "\",";
  payload += "\"device_file_name\":\"" + jsonEscape(deviceFileName ? deviceFileName : "") + "\",";
  payload += "\"server_file_name\":\"" + jsonEscape(serverFileName ? serverFileName : "") + "\",";
  payload += "\"bytes_written\":" + String(bytesWritten);
  payload += "}";
  const String url = String(SERVER_BASE_URL) + "/api/device/task-complete";
  postJson(url, payload, nullptr);
}

bool writeHttpStreamToFlash(const char *url, const String &assetName, String &deviceFileNameOut, uint32_t &bytesWrittenOut) {
  if (!gTimeSynced || !hasValidLocalTime()) {
    gTimeSynced = syncNetworkTime();
  }
  if (!gTimeSynced || !hasValidLocalTime()) {
    setLastError("time not synced");
    return false;
  }

  HTTPClient http;
  http.begin(url);
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    setLastError("asset GET failed");
    http.end();
    return false;
  }

  const int contentLength = http.getSize();
  if (contentLength <= 0) {
    setLastError("missing content length");
    http.end();
    return false;
  }

  const uint32_t allocatedBytes = (static_cast<uint32_t>(contentLength) + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  uint32_t startAddr = 0;
  const bool reusedExtent = embedded_flash_fs::allocateExtent(gFs, allocatedBytes, startAddr);
  if (!reusedExtent) {
    startAddr = (nextFreeDataAddr() + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  }
  if (startAddr + allocatedBytes > W25_TOTAL_BYTES) {
    setLastError("not enough flash space");
    http.end();
    return false;
  }

  const uint32_t triggerCount = gFs.header.nextTriggerCount;
  const time_t nowLocal = currentLocalEpoch();
  const String deviceFileName = makeDeviceFileName(assetName, triggerCount, nowLocal);
  const uint8_t format = detectFileFormat(assetName);
  const int stagedIndex = stageFileEntry(deviceFileName, startAddr, static_cast<uint32_t>(contentLength), allocatedBytes, static_cast<uint32_t>(nowLocal), triggerCount, format);
  if (stagedIndex < 0) {
    setLastError("metadata stage failed");
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  uint8_t buffer[1024];
  uint32_t bytesWritten = 0;

  setProgress(0, contentLength);
  setDeviceState("DOWNLOADING", deviceFileName.c_str());
  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  w25EraseRange(startAddr, allocatedBytes);
  xSemaphoreGive(gFlashMutex);

  while (http.connected() && bytesWritten < static_cast<uint32_t>(contentLength)) {
    const size_t availableBytes = stream->available();
    if (availableBytes == 0) {
      delay(5);
      continue;
    }

    const size_t toRead = min(static_cast<size_t>(sizeof(buffer)), min(static_cast<size_t>(availableBytes), static_cast<size_t>(contentLength - bytesWritten)));
    const int actuallyRead = stream->readBytes(buffer, toRead);
    if (actuallyRead <= 0) {
      delay(5);
      continue;
    }

    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    w25WriteBytes(startAddr + bytesWritten, buffer, actuallyRead);
    xSemaphoreGive(gFlashMutex);

    bytesWritten += static_cast<uint32_t>(actuallyRead);
    setProgress(bytesWritten, contentLength);
  }

  http.end();

  if (bytesWritten != static_cast<uint32_t>(contentLength)) {
    abortFileEntry(stagedIndex);
    setLastError("download incomplete");
    return false;
  }

  if (!commitFileEntry(stagedIndex, bytesWritten, startAddr)) {
    abortFileEntry(stagedIndex);
    setLastError("metadata save failed");
    return false;
  }

  deviceFileNameOut = deviceFileName;
  bytesWrittenOut = bytesWritten;
  return true;
}

bool recordI2SToWavInFlash(uint32_t durationMs, String &deviceFileNameOut, uint32_t &bytesWrittenOut) {
  if (!gI2SReady) {
    setLastError("i2s not ready");
    return false;
  }
  if (!gTimeSynced || !hasValidLocalTime()) {
    gTimeSynced = syncNetworkTime();
  }
  if (!gTimeSynced || !hasValidLocalTime()) {
    setLastError("time not synced");
    return false;
  }

  const uint32_t dataBytes = (CAPTURE_SAMPLE_RATE * 2UL * durationMs) / 1000UL;
  const uint32_t fileBytes = WAV_HEADER_SIZE + dataBytes;
  const uint32_t allocatedBytes = (fileBytes + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);

  uint32_t startAddr = 0;
  const bool reusedExtent = embedded_flash_fs::allocateExtent(gFs, allocatedBytes, startAddr);
  if (!reusedExtent) {
    startAddr = (nextFreeDataAddr() + W25_SECTOR_SIZE - 1) & ~(W25_SECTOR_SIZE - 1);
  }
  if (startAddr + allocatedBytes > W25_TOTAL_BYTES) {
    setLastError("not enough flash space");
    return false;
  }

  const uint32_t triggerCount = gFs.header.nextTriggerCount;
  const time_t nowLocal = currentLocalEpoch();
  const String deviceFileName = makeDeviceFileName("inmp441.wav", triggerCount, nowLocal);
  const int stagedIndex = stageFileEntry(deviceFileName, startAddr, fileBytes, allocatedBytes, static_cast<uint32_t>(nowLocal), triggerCount, FILE_FORMAT_WAV);
  if (stagedIndex < 0) {
    setLastError("metadata stage failed");
    return false;
  }

  uint8_t wavHeader[WAV_HEADER_SIZE] = {};
  fillWavHeader(wavHeader, CAPTURE_SAMPLE_RATE, 16, 1, dataBytes);
  uint32_t audioProduced = 0;

  setDeviceState("RECORDING", deviceFileName.c_str(), "", "");
  setProgress(0, dataBytes);

  xSemaphoreTake(gFlashMutex, portMAX_DELAY);
  w25EraseRange(startAddr, allocatedBytes);
  w25WriteBytes(startAddr, wavHeader, sizeof(wavHeader));
  xSemaphoreGive(gFlashMutex);

  memset(&gRecordPipe, 0, sizeof(gRecordPipe));
  gRecordPipe.startAddr = startAddr + WAV_HEADER_SIZE;
  gRecordPipe.mutex = xSemaphoreCreateMutex();
  gRecordPipe.freeSlots = xSemaphoreCreateCounting(RECORD_PIPE_CHUNK_COUNT, RECORD_PIPE_CHUNK_COUNT);
  gRecordPipe.readySlots = xSemaphoreCreateCounting(RECORD_PIPE_CHUNK_COUNT, 0);
  if (gRecordPipe.mutex == nullptr || gRecordPipe.freeSlots == nullptr || gRecordPipe.readySlots == nullptr) {
    if (gRecordPipe.mutex != nullptr) {
      vSemaphoreDelete(gRecordPipe.mutex);
      gRecordPipe.mutex = nullptr;
    }
    if (gRecordPipe.freeSlots != nullptr) {
      vSemaphoreDelete(gRecordPipe.freeSlots);
      gRecordPipe.freeSlots = nullptr;
    }
    if (gRecordPipe.readySlots != nullptr) {
      vSemaphoreDelete(gRecordPipe.readySlots);
      gRecordPipe.readySlots = nullptr;
    }
    abortFileEntry(stagedIndex);
    setLastError("record pipe init failed");
    return false;
  }

  TaskHandle_t writerTaskHandle = nullptr;
  xTaskCreatePinnedToCore(recordFlashWriterTask, "rec_writer", 6144, &gRecordPipe, 2, &writerTaskHandle, 0);
  const uint64_t captureStartedUs = esp_timer_get_time();

  while (audioProduced < dataBytes) {
    if (xSemaphoreTake(gRecordPipe.freeSlots, pdMS_TO_TICKS(500)) != pdTRUE) {
      gRecordPipe.writerError = true;
      setLastError("record pipe full");
      break;
    }

    const size_t needBytes = min(static_cast<size_t>(RECORD_PIPE_CHUNK_BYTES), static_cast<size_t>(dataBytes - audioProduced));
    xSemaphoreTake(gRecordPipe.mutex, portMAX_DELAY);
    RecordPipeChunk &chunk = gRecordPipe.chunks[gRecordPipe.writeIndex];
    xSemaphoreGive(gRecordPipe.mutex);

    const size_t bytesRead = gI2S.readBytes(reinterpret_cast<char *>(chunk.data), needBytes);
    if (bytesRead == 0) {
      xSemaphoreGive(gRecordPipe.freeSlots);
      delay(1);
      continue;
    }

    xSemaphoreTake(gRecordPipe.mutex, portMAX_DELAY);
    chunk.sizeBytes = bytesRead;
    gRecordPipe.writeIndex = (gRecordPipe.writeIndex + 1) % RECORD_PIPE_CHUNK_COUNT;
    gRecordPipe.pendingCount += 1;
    xSemaphoreGive(gRecordPipe.mutex);
    xSemaphoreGive(gRecordPipe.readySlots);

    audioProduced += static_cast<uint32_t>(bytesRead);
    setProgress(audioProduced, dataBytes);
  }

  xSemaphoreTake(gRecordPipe.mutex, portMAX_DELAY);
  gRecordPipe.producerDone = true;
  xSemaphoreGive(gRecordPipe.mutex);
  xSemaphoreGive(gRecordPipe.readySlots);

  while (!gRecordPipe.writerDone) {
    delay(1);
  }

  if (gRecordPipe.mutex != nullptr) {
    vSemaphoreDelete(gRecordPipe.mutex);
    gRecordPipe.mutex = nullptr;
  }
  if (gRecordPipe.freeSlots != nullptr) {
    vSemaphoreDelete(gRecordPipe.freeSlots);
    gRecordPipe.freeSlots = nullptr;
  }
  if (gRecordPipe.readySlots != nullptr) {
    vSemaphoreDelete(gRecordPipe.readySlots);
    gRecordPipe.readySlots = nullptr;
  }

  const uint32_t captureElapsedMs = static_cast<uint32_t>((esp_timer_get_time() - captureStartedUs) / 1000ULL);
  Serial.printf("[record] capture_target_ms=%lu, capture_elapsed_ms=%lu, audio_bytes=%lu, flash_bytes=%lu\n",
                static_cast<unsigned long>(durationMs), static_cast<unsigned long>(captureElapsedMs), static_cast<unsigned long>(audioProduced),
                static_cast<unsigned long>(gRecordPipe.flashBytesWritten));

  if (gRecordPipe.writerError || gRecordPipe.flashBytesWritten != dataBytes || audioProduced != dataBytes) {
    abortFileEntry(stagedIndex);
    if (strlen(gLastError) == 0) {
      setLastError("record write incomplete");
    }
    return false;
  }

  if (!commitFileEntry(stagedIndex, fileBytes, startAddr)) {
    abortFileEntry(stagedIndex);
    setLastError("metadata save failed");
    return false;
  }

  deviceFileNameOut = deviceFileName;
  bytesWrittenOut = fileBytes;
  return true;
}

void recordFlashWriterTask(void *parameter) {
  auto *pipe = reinterpret_cast<RecordPipeState *>(parameter);

  while (true) {
    if (xSemaphoreTake(pipe->readySlots, pdMS_TO_TICKS(500)) != pdTRUE) {
      xSemaphoreTake(pipe->mutex, portMAX_DELAY);
      const bool done = pipe->producerDone && pipe->pendingCount == 0;
      xSemaphoreGive(pipe->mutex);
      if (done) {
        break;
      }
      continue;
    }

    xSemaphoreTake(pipe->mutex, portMAX_DELAY);
    if (pipe->pendingCount == 0) {
      const bool done = pipe->producerDone;
      xSemaphoreGive(pipe->mutex);
      if (done) {
        break;
      }
      continue;
    }

    RecordPipeChunk &chunk = pipe->chunks[pipe->readIndex];
    const size_t chunkBytes = chunk.sizeBytes;
    const uint32_t writeAddr = pipe->startAddr + pipe->flashBytesWritten;
    pipe->readIndex = (pipe->readIndex + 1) % RECORD_PIPE_CHUNK_COUNT;
    pipe->pendingCount -= 1;
    xSemaphoreGive(pipe->mutex);

    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    w25WriteBytes(writeAddr, chunk.data, chunkBytes);
    xSemaphoreGive(gFlashMutex);

    pipe->flashBytesWritten += static_cast<uint32_t>(chunkBytes);
    xSemaphoreGive(pipe->freeSlots);
  }

  pipe->writerDone = true;
  vTaskDelete(nullptr);
}

bool uploadFlashFileToServer(const String &deviceFileName, uint32_t startAddr, uint32_t fileSizeBytes, String &serverFileNameOut) {
  if (!ensureWiFiConnected()) {
    setLastError("wifi not connected");
    return false;
  }

  String host;
  uint16_t port = 80;
  String path;
  const String uploadUrl = String(SERVER_BASE_URL) + "/api/device/upload-audio";
  if (!parseHttpUrl(uploadUrl, host, port, path)) {
    setLastError("upload url parse failed");
    return false;
  }

  WiFiClient client;
  if (!client.connect(host.c_str(), port)) {
    setLastError("upload connect failed");
    return false;
  }

  client.print("POST " + path + " HTTP/1.1\r\n");
  client.print("Host: " + host + ":" + String(port) + "\r\n");
  client.print("Content-Type: audio/wav\r\n");
  client.print("Content-Length: " + String(fileSizeBytes) + "\r\n");
  client.print("X-Device-Id: " + String(DEVICE_ID) + "\r\n");
  client.print("X-File-Name: " + deviceFileName + "\r\n");
  client.print("Connection: close\r\n\r\n");

  uint8_t buffer[1024];
  uint32_t sent = 0;
  uint32_t addr = startAddr;
  setDeviceState("UPLOADING", deviceFileName.c_str(), "", "");
  setProgress(0, fileSizeBytes);

  while (sent < fileSizeBytes) {
    const size_t chunk = min(static_cast<size_t>(sizeof(buffer)), static_cast<size_t>(fileSizeBytes - sent));
    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    w25ReadData(addr, buffer, chunk);
    xSemaphoreGive(gFlashMutex);
    if (client.write(buffer, chunk) != chunk) {
      client.stop();
      setLastError("upload stream failed");
      return false;
    }
    addr += chunk;
    sent += static_cast<uint32_t>(chunk);
    setProgress(sent, fileSizeBytes);
  }

  String statusLine = client.readStringUntil('\n');
  if (!statusLine.startsWith("HTTP/1.1 200") && !statusLine.startsWith("HTTP/1.0 200")) {
    client.stop();
    setLastError("upload http failed");
    return false;
  }

  int contentLength = -1;
  while (client.connected()) {
    const String line = client.readStringUntil('\n');
    if (line == "\r" || line.length() == 0) {
      break;
    }
    if (line.startsWith("Content-Length:")) {
      contentLength = line.substring(strlen("Content-Length:")).toInt();
    }
  }

  String body;
  if (contentLength > 0) {
    body.reserve(contentLength);
  }
  const uint32_t waitStart = millis();
  while (millis() - waitStart < 5000) {
    while (client.available()) {
      body += static_cast<char>(client.read());
    }
    if (!client.connected()) {
      break;
    }
    delay(10);
  }
  client.stop();

  const String marker = "\"server_file_name\":\"";
  const int start = body.indexOf(marker);
  if (start >= 0) {
    const int valueStart = start + marker.length();
    const int end = body.indexOf('"', valueStart);
    if (end > valueStart) {
      serverFileNameOut = body.substring(valueStart, end);
    }
  }
  return true;
}

void recordUploadTaskRunner(void *parameter) {
  DownloadTask task = *reinterpret_cast<DownloadTask *>(parameter);
  delete reinterpret_cast<DownloadTask *>(parameter);

  char taskIdText[16];
  snprintf(taskIdText, sizeof(taskIdText), "%lu", static_cast<unsigned long>(task.taskId));
  setDeviceState("RECORDING", "inmp441.wav", taskIdText, "");
  clearLastError();

  String deviceFileName;
  uint32_t bytesWritten = 0;
  bool ok = recordI2SToWavInFlash(task.durationMs > 0 ? task.durationMs : CAPTURE_DURATION_MS, deviceFileName, bytesWritten);
  String serverFileName;

  if (ok) {
    const int fileIdx = findFileIndexByName(deviceFileName);
    if (fileIdx < 0) {
      ok = false;
      setLastError("recorded file missing");
    } else {
      const FileEntry &entry = gFs.entries[fileIdx];
      ok = uploadFlashFileToServer(deviceFileName, entry.startAddr, entry.sizeBytes, serverFileName);
    }
  }

  if (ok) {
    setDeviceState("IDLE", deviceFileName.c_str(), "", "");
    setProgress(0, 0);
    reportTaskComplete(task.taskId, "done", "recorded_and_uploaded", deviceFileName.c_str(), bytesWritten, serverFileName.c_str());
  } else {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    const String errText = gLastError;
    xSemaphoreGive(gStateMutex);
    setDeviceState("ERROR", deviceFileName.c_str(), taskIdText, errText.c_str());
    setProgress(0, 0);
    reportTaskComplete(task.taskId, "error", errText.c_str(), deviceFileName.c_str(), bytesWritten, serverFileName.c_str());
  }

  gDownloadActive = false;
  vTaskDelete(nullptr);
}

void downloadTaskRunner(void *parameter) {
  DownloadTask task = *reinterpret_cast<DownloadTask *>(parameter);
  delete reinterpret_cast<DownloadTask *>(parameter);

  char taskIdText[16];
  snprintf(taskIdText, sizeof(taskIdText), "%lu", static_cast<unsigned long>(task.taskId));
  setDeviceState("DOWNLOADING", task.assetName, taskIdText, "");
  clearLastError();

  String savedFileName;
  uint32_t bytesWritten = 0;
  bool ok = writeHttpStreamToFlash(task.assetUrl, String(task.assetName), savedFileName, bytesWritten);

  if (ok) {
    setDeviceState("IDLE", savedFileName.c_str(), "", "");
    setProgress(0, 0);
    reportTaskComplete(task.taskId, "done", "downloaded", savedFileName.c_str(), bytesWritten);
  } else {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    const String errText = gLastError;
    xSemaphoreGive(gStateMutex);
    setDeviceState("ERROR", task.assetName, taskIdText, errText.c_str());
    setProgress(0, 0);
    reportTaskComplete(task.taskId, "error", errText.c_str(), "", bytesWritten);
  }

  gDownloadActive = false;
  vTaskDelete(nullptr);
}

void maybeStartTaskPolling() {
  if (gDownloadActive || gCaptureActive || gCaptureArming) {
    return;
  }
  if (!ensureWiFiConnected()) {
    return;
  }
  if (millis() - gLastPollMs < POLL_INTERVAL_MS) {
    return;
  }
  gLastPollMs = millis();

  DownloadTask task {};
  if (!fetchNextTask(task)) {
    return;
  }

  DownloadTask *queuedTask = new DownloadTask;
  *queuedTask = task;
  gDownloadActive = true;
  if (strcmp(task.taskType, "record_upload") == 0) {
    xTaskCreatePinnedToCore(recordUploadTaskRunner, "rec_task", 12288, queuedTask, 2, nullptr, 1);
  } else {
    xTaskCreatePinnedToCore(downloadTaskRunner, "dl_task", 8192, queuedTask, 1, nullptr, 1);
  }
}

void setupHttpServer() {
  httpServer.on("/api/status", HTTP_GET, handleApiStatus);
  httpServer.on("/api/files", HTTP_GET, handleApiFiles);
  httpServer.on("/api/files/download", HTTP_GET, handleApiFileDownload);
  httpServer.on("/api/files", HTTP_DELETE, handleApiFileDelete);
  httpServer.on("/api/fs/empty-trash", HTTP_POST, handleApiFsEmptyTrash);
  httpServer.on("/api/fs/format", HTTP_POST, handleApiFsFormat);
  httpServer.begin();
}

void setupFlashAndFs() {
  pinMode(PIN_W25_CS, OUTPUT);
  digitalWrite(PIN_W25_CS, HIGH);
  w25spi.begin(PIN_W25_SCK, PIN_W25_MISO, PIN_W25_MOSI, PIN_W25_CS);

  gJedecId = w25ReadJedecId();
  Serial.print("JEDEC ID: 0x");
  Serial.println(gJedecId, HEX);
  if (gJedecId == 0 || gJedecId == 0xFFFFFF) {
    Serial.println("W25Q64 not detected.");
    while (true) {
      delay(1000);
    }
  }

  if (!loadFs()) {
    Serial.println("FS init failed.");
    while (true) {
      delay(1000);
    }
  }

  if (FORCE_W25_FORMAT_ON_BOOT) {
    Serial.println("FORCE_W25_FORMAT_ON_BOOT enabled: erasing W25Q64 and rebuilding FS...");
    xSemaphoreTake(gFlashMutex, portMAX_DELAY);
    w25EraseRange(0, W25_TOTAL_BYTES);
    xSemaphoreGive(gFlashMutex);
    initEmptyFs();
    if (!saveFs()) {
      Serial.println("Forced W25 format failed.");
      while (true) {
        delay(1000);
      }
    }
  }

  gFs.header.bootCount += 1;
  saveFs();
}

void setup() {
  Serial.begin(115200);
  delay(1200);
  Serial.println();
  Serial.println("ESP32-S3 + W25Q64 control node");

  gFlashMutex = xSemaphoreCreateMutex();
  gStateMutex = xSemaphoreCreateMutex();
  setupStatusLed();
  setDeviceState("BOOTING", "", "", "");
  setProgress(0, 0);

  setupFlashAndFs();
  setupTriggerTest();
  gI2SReady = setupI2SCapture();
  if (gI2SReady) {
    xTaskCreatePinnedToCore(captureTaskRunner, "cap_task", 8192, nullptr, 3, &gCaptureTaskHandle, 0);
    Serial.println("I2S capture ready.");
  } else {
    setLastError("i2s init failed");
    Serial.println("I2S capture disabled.");
  }

  if (connectToWiFi()) {
    gTimeSynced = syncNetworkTime();
    Serial.print("Time synced: ");
    Serial.println(gTimeSynced ? "yes" : "no");
  } else {
    gStatusLedMode = StatusLedMode::NoWiFi;
  }

  setupHttpServer();
  setDeviceState("IDLE", "", "", "");

  Serial.print("Local HTTP server: http://");
  Serial.print(WiFi.localIP());
  Serial.print(":");
  Serial.println(DEVICE_HTTP_PORT);
  Serial.print("Trigger test ready: input GPIO");
  Serial.print(PIN_TRIGGER_IN);
  Serial.print(" rising edge @ 3.3V -> IRQ GPIO");
  Serial.print(PIN_TRIGGER_OUT);
  Serial.print(", capture-ready GPIO ");
  Serial.print(PIN_CAPTURE_READY_OUT);
  Serial.print(", first-flash GPIO ");
  Serial.println(PIN_FLASH_WRITE_OUT);
  Serial.print("I2S pins: BCLK=");
  Serial.print(PIN_I2S_BCLK);
  Serial.print(", WS=");
  Serial.print(PIN_I2S_WS);
  Serial.print(", DIN=");
  Serial.println(PIN_I2S_DIN);
  Serial.println("INMP441 L/R expected at GND -> LEFT channel");
  Serial.print("WS2812 status LED pin=");
  Serial.println(PIN_WS2812);
}

void loop() {
  handleTriggerTest();
  updateStatusLed();
  httpServer.handleClient();
  maybeArmCaptureSlot();

  if (WiFi.status() == WL_CONNECTED && !gTimeSynced) {
    gTimeSynced = syncNetworkTime();
  } else if (WiFi.status() != WL_CONNECTED && strcmp(gDeviceState, "BOOTING") != 0 && strcmp(gDeviceState, "RECORDING") != 0 &&
             strcmp(gDeviceState, "UPLOADING") != 0 && strcmp(gDeviceState, "DOWNLOADING") != 0 && strcmp(gDeviceState, "ERROR") != 0) {
    gStatusLedMode = StatusLedMode::NoWiFi;
  }

  if (millis() - gLastHeartbeatMs >= HEARTBEAT_INTERVAL_MS) {
    gLastHeartbeatMs = millis();
    sendHeartbeat();
  }

  maybeStartTaskPolling();
  delay(5);
}
