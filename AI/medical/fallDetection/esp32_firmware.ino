/*
 * ESP32_Fall_Alert.ino
 * ---------------------------------------------------------------------------
 * Grandparent fall-detection prototype: ESP32 + MPU6050 firmware.
 *
 * SAFETY NOTICE: prototype only. Not a certified medical device. It must not
 * replace supervision or emergency services.
 *
 * WIRING
 *   MPU6050 VCC -> ESP32 3.3V
 *   MPU6050 GND -> ESP32 GND
 *   MPU6050 SDA -> ESP32 GPIO 21
 *   MPU6050 SCL -> ESP32 GPIO 22
 *
 * SERIAL PROTOCOL (115200 baud, one line per message, '\n' terminated)
 *
 *   ESP32 -> browser
 *     CSV sensor line (exactly 7 columns, 50 per second):
 *         timestamp,accX,accY,accZ,gyroX,gyroY,gyroZ
 *         timestamp = milliseconds since streaming started, acc in m/s^2
 *         (about 9.8 on the vertical axis at rest), gyro in deg/s
 *         (same units as the Step 1 firmware, so the website thresholds still fit)
 *     Status lines, ALWAYS starting with '#':
 *         #READY: ...                    firmware booted
 *         #SENSOR_OK: ...                MPU6050 working (repeated every 5 s)
 *         #SENSOR_ERROR: reason          MPU6050 problem
 *         #WIFI_CONNECTING               trying to join Wi-Fi
 *         #WIFI_CONNECTED: ip rssi=-60   joined Wi-Fi (repeated every 5 s)
 *         #WIFI_DISCONNECTED             not connected (repeated every 5 s)
 *         #NTFY_SENDING                  notification accepted, being sent
 *         #NTFY_OK HTTP 200              ntfy answered with HTTP 2xx
 *         #NTFY_ERROR: reason            notification failed
 *         #CMD_ERROR: reason             unknown / malformed command
 *
 *   browser -> ESP32
 *         NTFY|<topic>|message text\n      (topic = the last part of your ntfy.sh URL)
 *
 * HOW THE 50 Hz STREAM SURVIVES A NOTIFICATION
 *   - loop() (core 1) only reads the sensor, prints CSV and reads serial input.
 *   - The slow work (Wi-Fi reconnect, TLS handshake, HTTPS POST) runs in a
 *     separate FreeRTOS task pinned to core 0 (networkTask). loop() never
 *     waits for it, so sensor samples keep flowing while ntfy is being sent.
 *   - Both tasks print through sendLine(), which holds a mutex so a status
 *     line can never be inserted into the middle of a CSV line.
 * ---------------------------------------------------------------------------
 */

#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>

// ============================ USER SETTINGS ================================
// >>>>>>>>>>>>>>>>>>>>  ENTER YOUR WI-FI DETAILS HERE  <<<<<<<<<<<<<<<<<<<<<
const char* WIFI_SSID     = "Airtel_dhar_8708";
const char* WIFI_PASSWORD = "air70071";
// ===========================================================================

// ntfy settings. The topic is NOT stored here: the website sends it with every
// alert (NTFY|<topic>|<message>). Only letters, digits, - and _ are accepted.
const char*    NTFY_HOST  = "ntfy.sh";
const uint16_t NTFY_PORT  = 443;

// Timeouts (milliseconds). Worst case for one notification is
// connect + response = about 16 s, which is shorter than the browser's 25 s.
const uint32_t NTFY_CONNECT_TIMEOUT_MS  = 8000;
const uint32_t NTFY_RESPONSE_TIMEOUT_MS = 8000;
const uint32_t WIFI_RETRY_INTERVAL_MS   = 15000;  // re-issue WiFi.begin() this often while disconnected
const uint32_t STATUS_REPORT_INTERVAL_MS = 5000;  // repeat #WIFI_* / #SENSOR_* lines

// Hardware (do not change)
const int     I2C_SDA_PIN = 21;
const int     I2C_SCL_PIN = 22;
const uint8_t MPU_ADDR    = 0x68;

// Sampling: exactly 50 Hz = one sample every 20 000 microseconds.
const uint32_t SAMPLE_PERIOD_US = 20000;

// MPU6050 registers
const uint8_t REG_SMPLRT_DIV   = 0x19;
const uint8_t REG_CONFIG       = 0x1A;
const uint8_t REG_GYRO_CONFIG  = 0x1B;
const uint8_t REG_ACCEL_CONFIG = 0x1C;
const uint8_t REG_ACCEL_XOUT_H = 0x3B;
const uint8_t REG_PWR_MGMT_1   = 0x6B;
const uint8_t REG_WHO_AM_I     = 0x75;

// Sensor scale: accel +-8 g  -> 4096 LSB/g ; gyro +-500 deg/s -> 65.5 LSB/(deg/s)
const float ACCEL_LSB_PER_G   = 4096.0f;
const float GYRO_LSB_PER_DPS  = 65.5f;
const float GRAVITY           = 9.80665f;   // converts g to m/s^2

// Serial command limits
const size_t CMD_MAX_LEN   = 255;   // longest accepted command line
const size_t NTFY_MAX_MSG  = 180;   // longest accepted notification text (bytes)
const size_t NTFY_MAX_TOPIC = 64;   // longest accepted topic name

// ============================== GLOBALS ====================================
struct NtfyRequest {
  char topic[NTFY_MAX_TOPIC + 1];
  char message[NTFY_MAX_MSG + 1];
};

static SemaphoreHandle_t serialMutex = NULL;   // protects Serial output
static QueueHandle_t     ntfyQueue   = NULL;   // loop() -> networkTask
static volatile bool     ntfyBusy    = false;  // true from accept until reply sent

static bool     sensorOk       = false;
static uint32_t nextSampleUs   = 0;
static uint32_t startMs       = 0;      // streaming start; CSV timestamp = millis() - startMs
static uint32_t lastSensorErrMs = 0;
static uint32_t lastSensorStatusMs = 0;

static char   cmdBuf[CMD_MAX_LEN + 1];
static size_t cmdLen = 0;
static bool   cmdOverflow = false;

// ========================= SERIAL OUTPUT HELPERS ===========================
// Every complete line leaves through here, so lines from the two tasks never mix.
static void sendLine(const char* line) {
  if (serialMutex) xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.write((const uint8_t*)line, strlen(line));
  Serial.write((uint8_t)'\n');
  if (serialMutex) xSemaphoreGive(serialMutex);
}

static void sendLinef(const char* fmt, ...) {
  char buf[220];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  sendLine(buf);
}

// ============================== MPU6050 ====================================
static bool writeReg(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

static bool readReg(uint8_t reg, uint8_t &value) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)1, (bool)true) != 1) return false;
  value = (uint8_t)Wire.read();
  return true;
}

// Returns true when the MPU6050 answered and was configured.
static bool initMpu() {
  uint8_t who = 0;
  if (!readReg(REG_WHO_AM_I, who)) {
    sendLine("#SENSOR_ERROR: MPU6050 not found at 0x68 (check wiring SDA=21 SCL=22, 3.3V, GND)");
    return false;
  }
  if (!writeReg(REG_PWR_MGMT_1, 0x80)) return false;   // device reset
  delay(100);
  if (!writeReg(REG_PWR_MGMT_1, 0x01)) return false;   // wake up, clock = gyro X PLL
  delay(10);
  bool ok = true;
  ok &= writeReg(REG_SMPLRT_DIV, 0x00);
  ok &= writeReg(REG_CONFIG, 0x03);          // digital low-pass filter ~44 Hz (fine for 50 Hz sampling)
  ok &= writeReg(REG_GYRO_CONFIG, 0x08);     // FS_SEL=1 -> +-500 deg/s
  ok &= writeReg(REG_ACCEL_CONFIG, 0x10);    // AFS_SEL=2 -> +-8 g
  if (!ok) {
    sendLine("#SENSOR_ERROR: could not configure MPU6050 registers");
    return false;
  }
  if (who != 0x68) {
    sendLinef("#SENSOR_ERROR: unexpected WHO_AM_I 0x%02X (continuing; may be a clone)", who);
  }
  return true;
}

// Reads accel (g) and gyro (deg/s). Returns false on any I2C failure.
static bool readMpu(float &ax, float &ay, float &az, float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(REG_ACCEL_XOUT_H);
  if (Wire.endTransmission(false) != 0) return false;
  uint8_t got = Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)14, (bool)true);
  if (got != 14) {
    while (Wire.available()) Wire.read();   // discard partial data
    return false;
  }
  int16_t raw[7];                           // ax ay az temp gx gy gz
  for (int i = 0; i < 7; i++) {
    uint8_t hi = (uint8_t)Wire.read();
    uint8_t lo = (uint8_t)Wire.read();
    raw[i] = (int16_t)(((uint16_t)hi << 8) | lo);
  }
  ax = raw[0] / ACCEL_LSB_PER_G * GRAVITY;
  ay = raw[1] / ACCEL_LSB_PER_G * GRAVITY;
  az = raw[2] / ACCEL_LSB_PER_G * GRAVITY;
  gx = raw[4] / GYRO_LSB_PER_DPS;
  gy = raw[5] / GYRO_LSB_PER_DPS;
  gz = raw[6] / GYRO_LSB_PER_DPS;
  return true;
}

// ============================ NTFY (HTTPS) =================================
// Sends one notification. Runs ONLY inside networkTask, never in loop().
static void sendNtfy(const char* topic, const char* message) {
  if (WiFi.status() != WL_CONNECTED) {
    sendLine("#NTFY_ERROR: WiFi not connected");
    return;
  }
  sendLine("#NTFY_SENDING");

  // Choose priority / tag from the message prefix (plain ASCII headers only).
  const char* priority = "high";
  const char* tags     = "warning";
  if (strstr(message, "EMERGENCY") != NULL) {
    priority = "urgent";
    tags     = "rotating_light";
  }

  WiFiClientSecure client;
  // NOTE: certificate is NOT verified (setInsecure) to keep the prototype simple
  // and free of expiring root certificates. The alert text is not secret, but a
  // production system should pin/verify the ntfy.sh certificate chain.
  client.setInsecure();
  client.setHandshakeTimeout(8);   // seconds

  if (!client.connect(NTFY_HOST, NTFY_PORT, (int32_t)NTFY_CONNECT_TIMEOUT_MS)) {
    sendLine("#NTFY_ERROR: could not connect to ntfy.sh (TLS/DNS/network)");
    return;
  }

  char head[360];
  int n = snprintf(head, sizeof(head),
                   "POST /%s HTTP/1.1\r\n"
                   "Host: %s\r\n"
                   "User-Agent: ESP32-FallAlert/1.0\r\n"
                   "Title: Fall Alert\r\n"
                   "Priority: %s\r\n"
                   "Tags: %s\r\n"
                   "Content-Type: text/plain; charset=utf-8\r\n"
                   "Content-Length: %u\r\n"
                   "Connection: close\r\n"
                   "\r\n",
                   topic, NTFY_HOST, priority, tags, (unsigned)strlen(message));
  if (n <= 0 || n >= (int)sizeof(head)) {
    client.stop();
    sendLine("#NTFY_ERROR: request header too long");
    return;
  }
  client.write((const uint8_t*)head, (size_t)n);
  client.write((const uint8_t*)message, strlen(message));

  // Read only the HTTP status line, e.g. "HTTP/1.1 200 OK". vTaskDelay lets
  // other tasks (and the sensor loop on the other core) run while we wait.
  char line[96];
  size_t len = 0;
  bool gotLine = false;
  uint32_t start = millis();
  while (millis() - start < NTFY_RESPONSE_TIMEOUT_MS) {
    if (client.available() > 0) {
      int c = client.read();
      if (c < 0) continue;
      if (c == '\n') { gotLine = true; break; }
      if (c != '\r' && len < sizeof(line) - 1) line[len++] = (char)c;
    } else if (!client.connected()) {
      break;
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  line[len] = '\0';
  client.stop();

  if (!gotLine && len == 0) {
    sendLine("#NTFY_ERROR: no HTTP response from ntfy.sh (timeout)");
    return;
  }
  int code = 0;
  if (strncmp(line, "HTTP/", 5) == 0) {
    const char* sp = strchr(line, ' ');
    if (sp) code = atoi(sp + 1);
  }
  if (code >= 200 && code < 300) {
    sendLinef("#NTFY_OK HTTP %d", code);
  } else if (code > 0) {
    sendLinef("#NTFY_ERROR: HTTP %d from ntfy.sh", code);
  } else {
    sendLine("#NTFY_ERROR: unreadable HTTP response");
  }
}

// ============================ NETWORK TASK =================================
static void reportWifi(bool connected) {
  if (connected) {
    sendLinef("#WIFI_CONNECTED: %s rssi=%d", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
  } else {
    sendLine("#WIFI_DISCONNECTED");
  }
}

// Runs on core 0: keeps Wi-Fi alive and performs queued notifications.
static void networkTask(void* param) {
  (void)param;
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  sendLine("#WIFI_CONNECTING");
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t lastBeginMs  = millis();
  uint32_t lastReportMs = 0;
  bool     wasConnected = false;

  for (;;) {
    // ---- Wi-Fi supervision (non-blocking) ----
    bool connected = (WiFi.status() == WL_CONNECTED);
    uint32_t now = millis();
    if (connected != wasConnected) {
      wasConnected = connected;
      reportWifi(connected);
      lastReportMs = now;
      if (!connected) lastBeginMs = now;
    } else if (now - lastReportMs >= STATUS_REPORT_INTERVAL_MS) {
      lastReportMs = now;
      if (connected) reportWifi(true);
      else sendLine("#WIFI_CONNECTING");
    }
    if (!connected && now - lastBeginMs >= WIFI_RETRY_INTERVAL_MS) {
      lastBeginMs = now;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);   // reconnect
    }

    // ---- Notification work ----
    NtfyRequest req;
    if (xQueueReceive(ntfyQueue, &req, pdMS_TO_TICKS(50)) == pdTRUE) {
      sendNtfy(req.topic, req.message);
      ntfyBusy = false;
    }
  }
}

// ========================= SERIAL COMMAND INPUT ============================
// Parses "NTFY|topic|message". Never blocks; hands the work to networkTask.
static void processCommand(char* cmd) {
  if (strncmp(cmd, "NTFY|", 5) != 0) {
    sendLine("#CMD_ERROR: unknown command");
    return;
  }
  char* topic = cmd + 5;
  char* sep = strchr(topic, '|');
  if (!sep) {
    sendLine("#NTFY_ERROR: malformed command (expected NTFY|topic|message)");
    return;
  }
  *sep = '\0';
  char* message = sep + 1;

  size_t topicLen = strlen(topic);
  bool topicOk = topicLen >= 1 && topicLen <= NTFY_MAX_TOPIC;
  for (size_t k = 0; topicOk && k < topicLen; k++) {
    char t = topic[k];
    topicOk = (t >= 'a' && t <= 'z') || (t >= 'A' && t <= 'Z') || (t >= '0' && t <= '9') || t == '-' || t == '_';
  }
  if (!topicOk) {
    sendLine("#NTFY_ERROR: invalid topic name (letters, digits, - and _ only)");
    return;
  }
  if (message[0] == '\0') {
    sendLine("#NTFY_ERROR: empty message");
    return;
  }
  if (ntfyBusy) {
    sendLine("#NTFY_ERROR: busy (previous notification still in progress)");
    return;
  }

  NtfyRequest req;
  memcpy(req.topic, topic, topicLen + 1);
  size_t i = 0;
  for (; message[i] != '\0' && i < NTFY_MAX_MSG; i++) {
    char c = message[i];
    req.message[i] = ((unsigned char)c < 0x20) ? ' ' : c;   // strip control characters
  }
  req.message[i] = '\0';

  ntfyBusy = true;
  if (xQueueSend(ntfyQueue, &req, 0) != pdTRUE) {
    ntfyBusy = false;
    sendLine("#NTFY_ERROR: internal queue full");
  }
}

// Collects bytes into a line buffer; CSV output is never touched here.
static void handleSerialInput() {
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c < 0) break;
    if (c == '\r') continue;
    if (c == '\n') {
      if (cmdOverflow) {
        sendLine("#NTFY_ERROR: command too long");
      } else if (cmdLen > 0) {
        cmdBuf[cmdLen] = '\0';
        processCommand(cmdBuf);
      }
      cmdLen = 0;
      cmdOverflow = false;
      continue;
    }
    if (cmdLen < CMD_MAX_LEN) cmdBuf[cmdLen++] = (char)c;
    else cmdOverflow = true;
  }
}

// ================================ SETUP ====================================
void setup() {
  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  serialMutex = xSemaphoreCreateMutex();
  ntfyQueue   = xQueueCreate(1, sizeof(NtfyRequest));

  sendLine("#READY: ESP32 fall alert firmware 1.1 (50 Hz CSV in m/s2 and deg/s, ntfy over Wi-Fi)");

  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(400000);
  Wire.setTimeOut(50);                 // ms; a dead I2C bus cannot hang loop()
  sensorOk = initMpu();
  if (sensorOk) {
    sendLine("#SENSOR_OK: MPU6050 0x68, accel +-8g, gyro +-500dps, 50 Hz");
  }

  // Network + HTTPS work lives on core 0 so loop() on core 1 keeps its 50 Hz timing.
  xTaskCreatePinnedToCore(networkTask, "network", 16384, NULL, 1, NULL, 0);

  startMs = millis();
  nextSampleUs = micros() + SAMPLE_PERIOD_US;
}

// ================================= LOOP ====================================
void loop() {
  handleSerialInput();

  uint32_t nowUs = micros();
  int32_t  untilNext = (int32_t)(nextSampleUs - nowUs);

  if (untilNext > 0) {
    // Not time yet. Sleep one tick when there is plenty of time, otherwise spin
    // so the next sample starts on time.
    if (untilNext > 1500) vTaskDelay(1);
    return;
  }

  // ---- time for a sample ----
  uint32_t tsMs = millis() - startMs;
  nextSampleUs += SAMPLE_PERIOD_US;
  if ((int32_t)(nowUs - nextSampleUs) > (int32_t)(5 * SAMPLE_PERIOD_US)) {
    nextSampleUs = nowUs + SAMPLE_PERIOD_US;   // fell far behind: resynchronise
  }

  if (sensorOk) {
    float ax, ay, az, gx, gy, gz;
    if (readMpu(ax, ay, az, gx, gy, gz)) {
      char buf[120];
      snprintf(buf, sizeof(buf), "%lu,%.4f,%.4f,%.4f,%.3f,%.3f,%.3f",
               (unsigned long)tsMs, ax, ay, az, gx, gy, gz);
      sendLine(buf);
    } else {
      sensorOk = false;
      lastSensorErrMs = tsMs;
      sendLine("#SENSOR_ERROR: MPU6050 read failed");
    }
  } else if (tsMs - lastSensorErrMs >= 2000) {
    // Sensor down: retry every 2 s (this brief re-init is the only blocking step).
    lastSensorErrMs = tsMs;
    sensorOk = initMpu();
    if (sensorOk) sendLine("#SENSOR_OK: MPU6050 recovered");
    else sendLine("#SENSOR_ERROR: MPU6050 not responding");
  }

  // Periodic heartbeat so a browser that connects later learns the sensor state.
  if (sensorOk && tsMs - lastSensorStatusMs >= STATUS_REPORT_INTERVAL_MS) {
    lastSensorStatusMs = tsMs;
    sendLine("#SENSOR_OK: MPU6050 0x68, accel +-8g, gyro +-500dps, 50 Hz");
  }
}
