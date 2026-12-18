#include "matrix.h"
#include "radio.h"
#include <Arduino.h>
#include <FastLED.h>
#include <SparkFun_BMI270_Arduino_Library.h>
#include <Wire.h>

namespace {
constexpr int pinKey = 39;
constexpr int pinLeds = 27;
CRGB pixels[25];
matrix::Snapshot data;
matrix::View view;
matrix::Button button;
uint32_t lastInput = 0, lastDraw = 0, lastMotion = 0, frames = 0;
bool online = false, ack = false, wireless = false, blank = false;
int z = 0;
enum Sensor { NONE, MPU, BMI } imu = NONE;
BMI270 bmi;

bool readImu(uint8_t reg, uint8_t size) {
  Wire.beginTransmission(0x68);
  Wire.write(reg);
  return Wire.endTransmission(false) == 0 &&
         Wire.requestFrom(uint8_t(0x68), size) == size;
}

Sensor startImu() {
  if (!Wire.begin(25, 21, 400000))
    return NONE;
  Wire.setTimeOut(15);
  // The second Atom Matrix revision uses a BMI270 on the same pins.
  if (readImu(0x00, 1) && Wire.read() == 0x24)
    return bmi.beginI2C(0x68, Wire) == BMI2_OK ? BMI : NONE;
  if (!readImu(0x75, 1) || Wire.read() != 0x19)
    return NONE;
  Wire.beginTransmission(0x68);
  Wire.write(0x6b);
  Wire.write(0x01);
  if (Wire.endTransmission())
    return NONE;
  delay(15);
  Wire.beginTransmission(0x68);
  Wire.write(0x1c);
  Wire.write(0x00); // +/- 2 g
  return Wire.endTransmission() == 0 ? MPU : NONE;
}

void motion() {
  static bool armed = false;
  static int n = 0;
  if (imu == BMI && bmi.getSensorData() == BMI2_OK) {
    z = -int(bmi.data.accelZ * 16384);
  } else if (imu == MPU && readImu(0x3f, 2)) {
    const uint8_t high = Wire.read();
    z = -int(int16_t((uint16_t(high) << 8) | Wire.read()));
  } else {
    blank = false;
    n = 0;
    return;
  }
  if (z > 10000)
    armed = true;
  if (!armed || z > -10000) {
    blank = false;
    n = 0;
  } else if (z < -13500 && n < 7)
    blank = (++n == 7);
}

void receive(uint32_t now) {
  static char line[matrix::maxLine];
  static size_t n = 0;
  static bool overflow = false;
  for (int budget = 600; budget > 0 && Serial.available() > 0; --budget) {
    const int c = Serial.read();
    if (c == '\n') {
      if (!overflow && radio::usbCommand(line, n)) {
        memset(line, 0, sizeof(line));
      } else if (!overflow && n == 1 && line[0] == '?') {
        // Read the current LED buffer without refreshing the watchdog.
        ack = true;
      } else if (!overflow && data.accept(line, n)) {
        online = true;
        ack = true;
        lastInput = now;
      }
      n = 0;
      overflow = false;
    } else if (n < sizeof(line))
      line[n++] = c;
    else
      overflow = true;
  }
}

void draw(uint32_t now) {
  char map[26];
  bool hidden = false;
  if (online)
    hidden = view.select(data, map);
  else
    strcpy(map, "x...x.x.x...x...x.x.x...x");
  matrix::RGB rgb[25];
  matrix::render(map, now, view.dim, blank, hidden, online && data.partial, rgb,
                 data.brightness);
  for (int i = 0; i < 25; ++i)
    pixels[i] = CRGB(rgb[i].r, rgb[i].g, rgb[i].b);
  FastLED.show();
  ++frames;
  if (ack) {
    char response[256];
    // Report the frame just submitted, never the source labels.
    char hex[151];
    for (int i = 0; i < 25; ++i)
      snprintf(hex + 6 * i, 7, "%02X%02X%02X", rgb[i].r, rgb[i].g, rgb[i].b);
    snprintf(response, sizeof(response), "A2 %04X %c %d %d %d %d %u %s %s %d\n",
             data.seq, view.mode, view.dim, blank, imu, z, frames, map, hex,
             data.brightness);
    if (wireless)
      radio::acknowledge(response);
    else
      Serial.print(response);
    ack = false;
    wireless = false;
  }
}
} // namespace

void setup() {
  pinMode(pinKey, INPUT);
  Serial.setRxBufferSize(1024);
  Serial.begin(115200);
  FastLED.addLeds<WS2812, pinLeds, GRB>(pixels, 25);
  FastLED.setDither(0);
  FastLED.clear(true);
  imu = startImu();
  radio::begin();
}

void loop() {
  const uint32_t now = millis();
  receive(now);
  if (!ack && radio::receive(data)) {
    ack = true;
    wireless = true;
    online = true;
    lastInput = now;
  }
  if (online && now - lastInput >= matrix::timeoutMs) {
    online = false;
    view.mode = '*';
  }
  button.sample(digitalRead(pinKey) == LOW, now, view, data);
  view.expire(now);
  if (imu && now - lastMotion >= 100) {
    motion();
    lastMotion = now;
  }
  if (ack || now - lastDraw >= 25) {
    draw(now);
    lastDraw = now;
  }
  delay(2);
}
