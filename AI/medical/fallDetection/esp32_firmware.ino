/*
  AI GRANDPARENT FALL DETECTION - STEP 1 FIRMWARE
  ESP32 + MPU6050 -> USB Serial -> Browser (Web Serial API)

  Wiring:
    MPU6050 VCC -> ESP32 3.3V
    MPU6050 GND -> ESP32 GND
    MPU6050 SDA -> ESP32 GPIO 21
    MPU6050 SCL -> ESP32 GPIO 22

  Serial output at 115200 baud, one line every 20 ms (50 Hz):
    timestamp,accX,accY,accZ,gyroX,gyroY,gyroZ

  Units:
    timestamp = milliseconds since the ESP32 started streaming
    acc       = meters per second squared (m/s^2), about 9.8 on the axis pointing up/down at rest
    gyro      = degrees per second (deg/s)

  Lines that start with '#' are status messages (not sensor data).
  The website ignores them for data but shows them in its log.

  Only the built-in Wire library is used. No extra libraries needed.
*/

#include <Wire.h>

// ---------- Settings ----------
const uint8_t MPU_ADDR = 0x68;                  // Default I2C address of the MPU6050
const int SDA_PIN = 21;                         // I2C data pin
const int SCL_PIN = 22;                         // I2C clock pin
const unsigned long SAMPLE_RATE_HZ = 50;        // Target sampling frequency
const unsigned long SAMPLE_PERIOD_US = 1000000UL / SAMPLE_RATE_HZ;  // 20000 us

// Sensor ranges (must stay the same in all later steps)
// Accelerometer +/-8 g  -> 4096 LSB per g
// Gyroscope +/-500 dps  -> 65.5 LSB per dps
const float ACCEL_LSB_PER_G = 4096.0;
const float GYRO_LSB_PER_DPS = 65.5;
const float GRAVITY = 9.80665;                  // Converts g to m/s^2

// ---------- MPU6050 registers ----------
const uint8_t REG_PWR_MGMT_1   = 0x6B;
const uint8_t REG_CONFIG       = 0x1A;
const uint8_t REG_GYRO_CONFIG  = 0x1B;
const uint8_t REG_ACCEL_CONFIG = 0x1C;
const uint8_t REG_ACCEL_XOUT_H = 0x3B;
const uint8_t REG_WHO_AM_I     = 0x75;

unsigned long nextSampleUs = 0;   // When the next sample is due (microseconds)
unsigned long startMs = 0;        // Time when streaming started (milliseconds)

// Write one byte into an MPU6050 register
void writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

// Read one byte from an MPU6050 register
uint8_t readRegister(uint8_t reg) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.endTransmission(false);
  Wire.requestFrom((int)MPU_ADDR, 1);
  return Wire.available() ? Wire.read() : 0xFF;
}

// True if the MPU6050 answers on the I2C bus
bool sensorIsConnected() {
  Wire.beginTransmission(MPU_ADDR);
  return Wire.endTransmission() == 0;
}

// Wake up the sensor and configure filter and ranges
void setupSensor() {
  writeRegister(REG_PWR_MGMT_1, 0x00);    // Leave sleep mode
  delay(100);
  writeRegister(REG_CONFIG, 0x03);        // Low-pass filter about 44 Hz (less noise)
  writeRegister(REG_GYRO_CONFIG, 0x08);   // Gyroscope +/-500 deg/s
  writeRegister(REG_ACCEL_CONFIG, 0x10);  // Accelerometer +/-8 g
}

// Read all six values in one burst. Returns false if the read failed.
bool readSensor(float &ax, float &ay, float &az, float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(REG_ACCEL_XOUT_H);
  if (Wire.endTransmission(false) != 0) return false;

  // 14 bytes: accel X,Y,Z (6) + temperature (2) + gyro X,Y,Z (6)
  if (Wire.requestFrom((int)MPU_ADDR, 14) != 14) return false;

  int16_t rawAx = (Wire.read() << 8) | Wire.read();
  int16_t rawAy = (Wire.read() << 8) | Wire.read();
  int16_t rawAz = (Wire.read() << 8) | Wire.read();
  Wire.read(); Wire.read();               // Skip the temperature bytes
  int16_t rawGx = (Wire.read() << 8) | Wire.read();
  int16_t rawGy = (Wire.read() << 8) | Wire.read();
  int16_t rawGz = (Wire.read() << 8) | Wire.read();

  ax = rawAx / ACCEL_LSB_PER_G * GRAVITY;   // m/s^2
  ay = rawAy / ACCEL_LSB_PER_G * GRAVITY;
  az = rawAz / ACCEL_LSB_PER_G * GRAVITY;
  gx = rawGx / GYRO_LSB_PER_DPS;            // deg/s
  gy = rawGy / GYRO_LSB_PER_DPS;
  gz = rawGz / GYRO_LSB_PER_DPS;
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(1500);                              // Give the browser time to start listening

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);                    // 400 kHz I2C

  Serial.println("# AI GRANDPARENT FALL DETECTION - STEP 1");

  // Keep checking until the sensor answers, so the website can show the problem
  while (!sensorIsConnected()) {
    Serial.println("# ERROR: MPU6050 not found. Check wiring (VCC 3.3V, GND, SDA 21, SCL 22).");
    delay(1000);
  }

  setupSensor();
  Serial.print("# MPU6050 found. WHO_AM_I = 0x");
  Serial.println(readRegister(REG_WHO_AM_I), HEX);
  Serial.println("# Streaming: timestamp,accX,accY,accZ,gyroX,gyroY,gyroZ at 50 Hz");

  startMs = millis();
  nextSampleUs = micros();
}

void loop() {
  // Wait until the next 20 ms slot, which keeps the rate steady at 50 Hz
  if ((long)(micros() - nextSampleUs) < 0) return;
  nextSampleUs += SAMPLE_PERIOD_US;

  float ax, ay, az, gx, gy, gz;
  if (!readSensor(ax, ay, az, gx, gy, gz)) {
    Serial.println("# ERROR: MPU6050 read failed");
    return;
  }

  // Build the whole CSV line first, then send it in one piece
  char line[110];
  snprintf(line, sizeof(line), "%lu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f",
           millis() - startMs, ax, ay, az, gx, gy, gz);
  Serial.println(line);
}
