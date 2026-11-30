// sensor_prototype.ino: our Sensor Prototype. Started from the template's
// oled_demo.ino (bench.ino plus a 0.96in OLED readout).
//
// Prints "cm 42.5 ping 42.5 moisture 512 breath 3 name deserter" lines at 9600
// for sense-serial.js: cm is the cleaned-up distance, ping the raw one (0 = no
// echo), name what the screen calls you right now.
// The piece names you with the charter's words. Close and breathing on the
// probe: DEVOTED, blue LED, silent. Close but not breathing, or drifting off:
// DESERTER, white LED and a slow beep, then from 50 cm a flashing red LED and
// a siren that speeds up. Past 150 cm for 5 s: NOBODY, everything quiet.
//
// One screen. On the two-colour panels the top 16 rows are yellow: that strip
// is the status (whether a breath counts, readings per second). The blue below
// is the name, big enough to read from 1 m away, then the distance and the
// breath number small along the bottom.
//
// Wiring, Arduino Nano:
//   HC-SR04  VCC -> 5V    GND -> GND    TRIG -> D9    ECHO -> D10
//   OLED     VCC -> 5V    GND -> GND    SDA  -> A4    SCL  -> A5
//   Soil     VCC -> 5V    GND -> GND    AOUT -> A0   (capacitive v2.0, our breath sensor)
//   Buzzer   +   -> D4    -   -> GND
//   LEDs     D5 -> 5k ohm -> blue long leg, D6 -> white, D7 -> red; short legs -> GND
// The OLED is an SSD1306, 128 x 64, I2C at 0x3C. Needs the U8g2 library.

#include <U8g2lib.h>
#include <Wire.h>

// Page mode: draws the screen in eight strips with a 128-byte buffer, because
// the Nano has 2 KB of RAM and a full frame would take half of it.
U8G2_SSD1306_128X64_NONAME_1_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

const int TRIG = 9;
const int ECHO = 10;
const int MOISTURE = A0;         // soil sensor AOUT (the yellow wire)
const int BUZZER = 4;            // buzzer + leg (the longer one)
const int LED_BLUE = 5;
const int LED_WHITE = 6;
const int LED_RED = 7;

// ---- Tuning: change these from what the Serial Monitor shows, and log every
// change in the README break log. ----------------------------------------------
const float FADE_CM = 12.0;      // past this, or with no breath: blue -> white
const float WARN_CM = 25.0;      // past this: white -> red, and the siren starts
const float WARN_GAP = 5.0;      // once red, it stays red until under WARN_CM - WARN_GAP (the State Table's GAP)
const float ALARM_CM = 150.0;    // past this: nobody (the browser's "present" line)
const int BREATH_DELTA = 9;      // how far "breath" must rise to count as a breath (halved from 18 for the challenge)
const int BREATH_GAP = 3;        // once over the line, breath may dip this far and still count
const unsigned long BREATH_HOLD_MS = 3000;   // breath must stay up this long to count (the charter's 3 s)
const unsigned long BREATH_GRACE_MS = 5000;  // one breath keeps it chill this long
const unsigned long WARN_HOLD_MS = 2000;     // must stay 50-150 cm this long before the siren (the charter's 2 s)
const unsigned long ALARM_HOLD_MS = 5000;    // must stay past ALARM_CM this long first (the charter's 5 s)
const unsigned long ALARM_MAX_MS = 60000;    // the siren gives up after this (0 = never)
// White's warning beep, before the siren.
const unsigned long FADE_BEEP_MS = 2000;     // white: one beep this often
const int FADE_BEEP_HZ = 1200;

// The four levels. Plain numbers rather than an enum, because the Arduino IDE's
// auto-generated prototypes can trip over enums. The screen shows each one by
// its charter name: CHILL is DEVOTED, FADING and WARN are DESERTER, ALARM is
// NOBODY.
const uint8_t CHILL = 0;
const uint8_t FADING = 1;
const uint8_t WARN = 2;
const uint8_t ALARM = 3;
uint8_t level = ALARM;          // starts as nobody: the smoothed distance starts far away too
const char *NAMES[] = {"devoted", "deserter", "deserter", "nobody"};  // for the serial line, same order as the badge

float smooth = 200.0;            // the distance, smoothed; starts far away

// Cleaning up the distance (filterCm). A ping that hears no echo is a miss,
// not a reading of 400 cm: misses only count as "nothing there" once there
// are MISSES_FOR_FAR in a row.
const float FAR_CM = 400.0;      // what "nothing there" counts as
const uint8_t MISSES_FOR_FAR = 5;  // about 0.8 s of misses at 6 pings a second
float recent[3];                 // the last three real readings, for the median
uint8_t recentNext = 0;
uint8_t recentCount = 0;
uint8_t misses = 0;              // no-echo pings in a row
float held = FAR_CM;             // the last cleaned-up distance
uint8_t rate = 0;                // readings in the last second, for the header
uint8_t count = 0;
unsigned long rateStart = 0;

float moistSmooth = 0;           // the moisture reading, smoothed
float baseline = 0;              // what the sensor reads with nobody breathing on it
unsigned long lastBreath = 0;    // millis() of the last breath
bool breathedYet = false;        // no breath has counted since startup
bool breathUp = false;           // breath is over the line right now
unsigned long breathUpSince = 0; // when it went over
uint8_t candidate = 255;         // the level waiting out its hold; 255 = none yet
unsigned long candidateSince = 0;
unsigned long alarmSince = 0;    // when the alarm started
unsigned long sirenStep = 0;     // when the siren last changed pitch
bool sirenHigh = false;
unsigned long lastBeep = 0;      // when the last warning beep started; 0 = beep now

bool breathingNow(unsigned long now) {
  // A breath counts for BREATH_GRACE_MS after it, but only a real one: right
  // after startup nobody has breathed yet.
  return breathedYet && now - lastBreath < BREATH_GRACE_MS;
}

// The OLED can drop off the bus when a wire comes loose. Every couple of
// seconds, ask it for an answer. While it's gone the loop skips drawing, so
// it doesn't wait out a timeout on every frame; when it answers again it's
// started over, because a screen that lost power comes back blank.
const uint8_t OLED_ADDRESS = 0x3C;
const unsigned long OLED_CHECK_MS = 2000;
unsigned long oledCheckAt = 0;
bool oledLost = false;

void checkOled(unsigned long now) {
  if (now - oledCheckAt < OLED_CHECK_MS) return;
  oledCheckAt = now;
  Wire.clearWireTimeoutFlag();
  Wire.beginTransmission(OLED_ADDRESS);
  bool answers = Wire.endTransmission() == 0 && !Wire.getWireTimeoutFlag();
  if (!answers) {
    if (!oledLost) Serial.println("oled lost");
    oledLost = true;
    return;
  }
  if (oledLost) {
    oled.begin();
    oled.setBusClock(400000);
    oledLost = false;
    Serial.println("oled back");
  }
}

float readCm() {
  // Some HC-SR04s hold ECHO high for a while after a ping that heard nothing,
  // and ignore a new trigger until it drops, so one miss turns into many.
  // Wait for ECHO to go low first.
  unsigned long waitStart = micros();
  while (digitalRead(ECHO) == HIGH && micros() - waitStart < 60000) {}
  digitalWrite(TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG, LOW);
  unsigned long us = pulseIn(ECHO, HIGH, 30000);
  return us ? us / 58.0 : 0;      // 0 = no echo
}

float median3(float a, float b, float c) {
  return max(min(a, b), min(max(a, b), c));
}

float filterCm(float raw) {
  // A miss, or a reading past the sensor's range, keeps the last distance until
  // there are MISSES_FOR_FAR in a row. Real readings go through a median of the
  // last three, which drops a single wild one.
  if (raw <= 0 || raw > FAR_CM) {
    if (misses < 255) misses++;
    if (misses >= MISSES_FOR_FAR) held = FAR_CM;
    return held;
  }
  misses = 0;
  recent[recentNext] = raw;
  recentNext = (recentNext + 1) % 3;
  if (recentCount < 3) recentCount++;
  held = recentCount < 3 ? raw : median3(recent[0], recent[1], recent[2]);
  return held;
}

void splash() {
  for (uint8_t r = 2; r < 70; r += 6) {
    oled.firstPage();
    do {
      oled.drawCircle(64, 32, r);
      if (r > 8) oled.drawCircle(64, 32, r - 8);
      oled.setFont(u8g2_font_6x12_tr);
      oled.drawStr(28, 36, "SENSOR LAYER");
    } while (oled.nextPage());
  }
}

void calibrateBreath() {
  // Average the sensor for about a second while nobody breathes on it. All
  // three LEDs stay on meanwhile, which also proves they are wired.
  digitalWrite(LED_BLUE, HIGH);
  digitalWrite(LED_WHITE, HIGH);
  digitalWrite(LED_RED, HIGH);
  oled.firstPage();
  do {
    oled.setFont(u8g2_font_6x12_tr);
    oled.drawStr(28, 36, "hands off...");
  } while (oled.nextPage());
  long sum = 0;
  for (int i = 0; i < 50; i++) {
    sum += analogRead(MOISTURE);
    delay(20);
  }
  baseline = sum / 50.0;
  moistSmooth = baseline;
}

void updateLevel(float cm, unsigned long now) {
  // Only breath AND closeness together keep it chill (and silent). Missing
  // either one is at least FADING; past that, the further away, the worse.
  bool breathedRecently = breathingNow(now);
  // The deserter line has a GAP: once someone is red, or on their way there,
  // they have to come WARN_GAP closer to go back, so swaying at 50 cm doesn't
  // flip between the white beep and the siren.
  bool onRedSide = level == WARN || candidate == WARN;
  float warnLine = onRedSide ? WARN_CM - WARN_GAP : WARN_CM;
  uint8_t want;
  if (breathedRecently && cm < FADE_CM) want = CHILL;
  else if (cm < warnLine) want = FADING;
  else if (cm < ALARM_CM) want = WARN;
  else want = ALARM;

  // The siren level and nobody each have to hold before the name changes
  // (2 s and 5 s, from the charter), so walking past doesn't set off the
  // siren and one bad echo doesn't read as nobody. Until then it keeps the
  // name it has.
  if (want != candidate) {
    candidate = want;
    candidateSince = now;
  }
  unsigned long hold = want == WARN ? WARN_HOLD_MS : want == ALARM ? ALARM_HOLD_MS : 0;
  uint8_t next = now - candidateSince >= hold ? want : level;

  if (next == level) return;
  if (level == WARN) noTone(BUZZER);
  if (next == WARN) {
    alarmSince = now;
    sirenStep = 0;
  }
  if (level == ALARM) tone(BUZZER, 2500, 60);  // someone arrived: one short chirp
  lastBeep = 0;                  // a new level beeps straight away
  level = next;
}

void updateOutputs(unsigned long now) {
  bool flash = (now / 150) % 2;  // fast flash: the siren
  digitalWrite(LED_BLUE, level == CHILL);
  digitalWrite(LED_WHITE, level == FADING);
  digitalWrite(LED_RED, level == WARN && flash);

  // White beeps slowly before the siren.
  if (level == FADING) {
    if (lastBeep == 0 || now - lastBeep >= FADE_BEEP_MS) {
      tone(BUZZER, FADE_BEEP_HZ, 80);
      lastBeep = now;
    }
    return;
  }
  // DEVOTED and NOBODY are silent; only the red level sirens.
  if (level != WARN) return;
  if (ALARM_MAX_MS != 0 && now - alarmSince >= ALARM_MAX_MS) {
    noTone(BUZZER);              // gave up; the red LED keeps flashing
    return;
  }
  // A two-tone siren that speeds up the longer they stay a deserter: each pitch
  // lasts 300 ms at first, down to 60 ms after 12 seconds.
  unsigned long step = 300 - min(now - alarmSince, 12000UL) / 50;
  if (sirenStep == 0 || now - sirenStep >= step) {
    sirenHigh = !sirenHigh;
    tone(BUZZER, sirenHigh ? 3000 : 1800);
    sirenStep = now;
  }
}

void drawHeader(unsigned long now) {
  // Rows 0-15, the yellow strip: whether a breath counts left, readings per
  // second right.
  oled.setFont(u8g2_font_6x12_tr);
  oled.drawStr(0, 11, breathingNow(now) ? "BREATHING" : "no breath");
  char buf[8];
  oled.setFont(u8g2_font_5x8_tr);
  itoa(rate, buf, 10);
  strcat(buf, "/s");
  int rw = oled.getStrWidth(buf);
  oled.drawStr(127 - rw, 10, buf);
  // a pulse that blinks once per reading, beside the rate
  if (count & 1) oled.drawDisc(127 - rw - 6, 7, 2);
  else oled.drawCircle(127 - rw - 6, 7, 2);
}

void drawName() {
  // The name, as big as fits: in logisoso22, DESERTER is 120 of the 128
  // pixels wide and 22 tall, so someone at 1 m can read it (#60).
  const char *labels[] = {"DEVOTED", "DESERTER", "DESERTER", "NOBODY"};
  const char *label = labels[level];
  oled.setFont(u8g2_font_logisoso22_tr);
  int x = (128 - oled.getStrWidth(label)) / 2;
  if (level == WARN) {             // the siren level: the letters cut out of a solid bar
    oled.drawBox(0, 17, 128, 34);
    oled.setDrawColor(0);
    oled.drawStr(x, 45, label);
    oled.setDrawColor(1);
  } else {
    oled.drawStr(x, 45, label);
  }
}

void drawReadings(float cm, int breath) {
  // The bottom row, small: the distance left, the breath number against what
  // it needs right.
  char buf[16];
  oled.setFont(u8g2_font_6x12_tr);
  // The smoothed value creeps toward 400 (no echo) but never reaches it.
  if (cm >= 399.0) {
    strcpy(buf, "---");
  } else {
    dtostrf(cm, 0, cm < 100 ? 1 : 0, buf);
  }
  strcat(buf, " cm");
  oled.drawStr(0, 63, buf);
  snprintf(buf, sizeof buf, "breath %d/%d", breath, BREATH_DELTA);
  oled.drawStr(127 - oled.getStrWidth(buf), 63, buf);
}

void setup() {
  Serial.begin(9600);            // sense-serial.js opens the port at this speed
  Serial.println("boot");        // checkpoints: the last one printed shows where it stopped
  pinMode(TRIG, OUTPUT);
  pinMode(ECHO, INPUT);
  pinMode(BUZZER, OUTPUT);
  pinMode(LED_BLUE, OUTPUT);
  pinMode(LED_WHITE, OUTPUT);
  pinMode(LED_RED, OUTPUT);
  tone(BUZZER, 2000, 150);       // startup beep: proves the buzzer is wired
  // A loose OLED wire can freeze the I2C bus forever. The timeout gives up
  // after 25 ms instead, so the sensors, LEDs and buzzer keep working.
  Wire.begin();
  Wire.setWireTimeout(25000, true);
  oled.begin();
  oled.setBusClock(400000);
  Serial.println("oled ok");
  splash();
  calibrateBreath();
  Serial.println("ready");
}

void loop() {
  unsigned long now = millis();
  float ping = readCm();
  float cm = filterCm(ping);

  // Breath makes the sensor read lower (damper), so "breath" is how far below
  // its baseline it sits. The baseline follows slow drift, like the room's
  // humidity, but is far too slow to follow a breath.
  int moisture = analogRead(MOISTURE);   // 0-1023; lower = wetter
  moistSmooth += (moisture - moistSmooth) * 0.3;
  baseline += (moistSmooth - baseline) * 0.001;
  int breath = (int)(baseline - moistSmooth);
  // A breath only counts once it has stayed over the line for BREATH_HOLD_MS,
  // so a short puff doesn't. The GAP lets it dip a little between breaths.
  if (breath > BREATH_DELTA - (breathUp ? BREATH_GAP : 0)) {
    if (!breathUp) {
      breathUp = true;
      breathUpSince = now;
    }
    if (now - breathUpSince >= BREATH_HOLD_MS) {
      lastBreath = now;
      breathedYet = true;
    }
  } else {
    breathUp = false;
  }

  smooth += (cm - smooth) * 0.35;

  updateLevel(smooth, now);
  updateOutputs(now);

  // Printed after updateLevel, so the name is the one this reading earned.
  Serial.print("cm ");
  Serial.print(cm, 1);
  Serial.print(" ping ");
  Serial.print(ping, 1);
  Serial.print(" moisture ");
  Serial.print(moisture);
  Serial.print(" breath ");
  Serial.print(breath);
  Serial.print(" name ");
  Serial.print(NAMES[level]);
  Serial.println();

  count++;
  if (millis() - rateStart >= 1000) {
    rate = count;
    count = 0;
    rateStart = millis();
  }

  checkOled(now);
  if (oledLost) return;
  oled.firstPage();
  do {
    drawHeader(now);
    drawName();
    drawReadings(smooth, breath);
  } while (oled.nextPage());
}
