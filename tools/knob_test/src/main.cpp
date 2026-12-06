// Knob wiring test. Flash this, open the serial monitor (115200), and follow the steps.
// It uses the same pins and the same decoding as the real firmware (esp32_aidot/knob.h).
// Your saved Wi-Fi / AiDot settings are NOT erased; re-flash the main firmware afterwards.
#include <Arduino.h>

#if defined(CONFIG_IDF_TARGET_ESP32)
static const int PIN_CLK = 32, PIN_DT = 33, PIN_SW = 25;
#else
static const int PIN_CLK = 4, PIN_DT = 5, PIN_SW = 6;
#endif

// ---- Encoder (interrupt, quadrature table) ----------------------------------------
static volatile int8_t g_acc = 0;
static volatile uint8_t g_prev = 3;
static volatile int g_detents = 0;     // + = right (clockwise), - = left
static volatile uint32_t g_edges = 0;  // raw pin changes, for "is anything wired?"
static volatile uint32_t g_lastDetentMs = 0, g_gapMs = 1000;

static void IRAM_ATTR encIsr() {
  static const int8_t T[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
  uint8_t s = (digitalRead(PIN_CLK) << 1) | digitalRead(PIN_DT);
  if (s == g_prev) return;
  g_edges = g_edges + 1;
  g_acc += T[(g_prev << 2) | s];
  g_prev = s;
  if (s == 3) {  // resting position (both high)
    if (g_acc >= 2 || g_acc <= -2) {
      uint32_t now = millis();
      g_gapMs = now - g_lastDetentMs;
      g_lastDetentMs = now;
      g_detents += g_acc > 0 ? 1 : -1;
    }
    g_acc = 0;
  }
}

// ---- Button (polled, debounced) ---------------------------------------------------
enum Btn { NONE, CLICK, DOUBLE, HOLD };
static Btn pollButton() {
  static bool stable = false, raw = false;  // true = pressed
  static uint32_t rawSince = 0, downAt = 0, lastUp = 0;
  static bool held = false, waitingDouble = false;
  uint32_t now = millis();
  bool r = digitalRead(PIN_SW) == LOW;
  if (r != raw) { raw = r; rawSince = now; }
  if (raw != stable && now - rawSince >= 30) {  // 30 ms debounce
    stable = raw;
    if (stable) { downAt = now; held = false; }
    else if (!held) {
      if (waitingDouble && now - lastUp < 350) { waitingDouble = false; return DOUBLE; }
      waitingDouble = true; lastUp = now;
    }
  }
  if (stable && !held && now - downAt >= 600) { held = true; waitingDouble = false; return HOLD; }
  if (!stable && waitingDouble && now - lastUp >= 350) { waitingDouble = false; return CLICK; }
  return NONE;
}

// ---- Output helpers ---------------------------------------------------------------
static int g_pct = 50;
static void printBar(const char* what) {
  char bar[21];
  int n = g_pct / 5;
  for (int i = 0; i < 20; i++) bar[i] = i < n ? '#' : '.';
  bar[20] = 0;
  Serial.printf("  %-22s [%s] %3d%%\n", what, bar, g_pct);
}
static void banner(const char* s) { Serial.printf("\n>>> %s\n", s); }

// ---- Guided steps -----------------------------------------------------------------
enum Step { S_RIGHT, S_LEFT, S_CLICK, S_DOUBLE, S_HOLD, S_FREE };
static Step g_step = S_RIGHT;
static int g_stepCount = 0;
static uint32_t g_stepStart = 0;
static bool g_hinted = false;

static void startStep(Step s) {
  g_step = s; g_stepCount = 0; g_stepStart = millis(); g_hinted = false;
  switch (s) {
    case S_RIGHT:  banner("STEP 1/5: Turn the knob RIGHT (clockwise) a few clicks."); break;
    case S_LEFT:   banner("STEP 2/5: Now turn it LEFT (counter-clockwise) a few clicks."); break;
    case S_CLICK:  banner("STEP 3/5: Press the knob down ONCE and let go."); break;
    case S_DOUBLE: banner("STEP 4/5: DOUBLE-click it (two quick presses)."); break;
    case S_HOLD:   banner("STEP 5/5: Press and HOLD it for about 1 second."); break;
    case S_FREE:
      Serial.println("\n==============================================");
      Serial.println("  ALL TESTS PASSED - your knob is wired right!");
      Serial.println("==============================================");
      Serial.println("Free play: turn slowly (fine steps) and fast (big steps), click, hold.");
      Serial.println("When done, re-flash the main firmware.");
      break;
  }
}

static void pass(const char* msg) {
  Serial.printf("  OK: %s\n", msg);
  startStep((Step)(g_step + 1));
}

void setup() {
  Serial.begin(115200);
  delay(300);
  pinMode(PIN_CLK, INPUT_PULLUP);
  pinMode(PIN_DT, INPUT_PULLUP);
  pinMode(PIN_SW, INPUT_PULLUP);
  g_prev = (digitalRead(PIN_CLK) << 1) | digitalRead(PIN_DT);
  attachInterrupt(digitalPinToInterrupt(PIN_CLK), encIsr, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_DT), encIsr, CHANGE);

  Serial.println("\n\n=========== KNOB WIRING TEST ===========");
  Serial.printf("Pins: CLK=GPIO%d  DT=GPIO%d  SW=GPIO%d  +=3V3  GND=GND\n", PIN_CLK, PIN_DT, PIN_SW);
  int c = digitalRead(PIN_CLK), d = digitalRead(PIN_DT), s = digitalRead(PIN_SW);
  Serial.printf("Pin levels at rest: CLK=%s DT=%s SW=%s\n", c ? "HIGH" : "LOW", d ? "HIGH" : "LOW",
                s ? "HIGH (not pressed)" : "LOW (pressed?)");
  if (!c && !d) Serial.println("  ! CLK and DT are both LOW: check + goes to 3V3 and GND to GND.");
  if (!s) Serial.println("  ! SW reads pressed without touching it: check the SW wire / GND.");
  Serial.println("Brightness starts at 50%. Slow turns = 2% steps, fast spins = up to 10%.");
  startStep(S_RIGHT);
}

void loop() {
  // Rotation
  noInterrupts();
  int d = g_detents; g_detents = 0;
  uint32_t gap = g_gapMs;
  interrupts();
  if (d != 0) {
    int dir = d > 0 ? 1 : -1;
    // same speed curve as the real firmware: >=150 ms apart = 2%, <=30 ms = 10%
    int step = gap >= 150 ? 2 : gap <= 30 ? 10 : 2 + (int)(8 * (150 - gap) / 120);
    for (int i = 0; i < abs(d); i++) g_pct = constrain(g_pct + dir * step, 0, 100);
    char what[32];
    snprintf(what, sizeof what, "%s %s (+-%d%%)", dir > 0 ? "RIGHT ->" : "<- LEFT ",
             step >= 6 ? "fast" : "slow", step);
    printBar(what);

    if (g_step == S_RIGHT) {
      if (dir > 0 && (g_stepCount += abs(d)) >= 3) pass("turning RIGHT detected.");
      else if (dir < 0) Serial.println("  ? That read as LEFT. If you really turned right, swap the CLK and DT wires\n    (or tick 'Reverse direction' on the Knob page later). Keep turning RIGHT.");
    } else if (g_step == S_LEFT) {
      if (dir < 0 && (g_stepCount += abs(d)) >= 3) pass("turning LEFT detected.");
    }
  }

  // Button
  switch (pollButton()) {
    case CLICK:
      Serial.println("  [button] CLICK  -> would TOGGLE the light");
      if (g_step == S_CLICK) pass("single click detected.");
      break;
    case DOUBLE:
      Serial.println("  [button] DOUBLE CLICK");
      if (g_step == S_DOUBLE) pass("double click detected.");
      else if (g_step == S_CLICK) pass("click detected (that was a double, which is fine).");
      break;
    case HOLD:
      g_pct = 100;
      printBar("[button] HOLD -> full");
      if (g_step == S_HOLD) pass("hold detected.");
      break;
    default: break;
  }

  // Hints if nothing happens
  if (!g_hinted && g_step != S_FREE && millis() - g_stepStart > 15000) {
    g_hinted = true;
    if (g_step <= S_LEFT) {
      if (g_edges == 0)
        Serial.printf("  ? No signal from the knob at all. Check CLK->GPIO%d, DT->GPIO%d, + ->3V3, GND->GND.\n", PIN_CLK, PIN_DT);
      else
        Serial.println("  ? Pins are changing but no full clicks yet - turn it a bit further each time.");
    } else {
      Serial.printf("  ? No button press seen. Check SW->GPIO%d and GND->GND.\n", PIN_SW);
    }
  }
  delay(5);
}
