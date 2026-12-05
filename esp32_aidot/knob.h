// Rotary encoder knob (KY-040 style: CLK, DT, SW, +, GND).
//  - Turning: brightness up/down. Step size grows with turning speed (slow = fine).
//  - Button: single click / double click / hold, each mapped to an action.
// The encoder is decoded in an interrupt and the button in its own FreeRTOS task,
// so turns and clicks are never lost while the main loop is busy talking to bulbs.
#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "aidot_bulb.h"

// ---- Pins (change here, or with build_flags = -DKNOB_PIN_CLK=xx ...) -------------
#if defined(CONFIG_IDF_TARGET_ESP32)
#define KNOB_DEFAULT_CLK 32
#define KNOB_DEFAULT_DT 33
#define KNOB_DEFAULT_SW 25
#else  // ESP32-S2/S3/C3/C6...
#define KNOB_DEFAULT_CLK 4
#define KNOB_DEFAULT_DT 5
#define KNOB_DEFAULT_SW 6
#endif
#ifndef KNOB_PIN_CLK
#define KNOB_PIN_CLK KNOB_DEFAULT_CLK
#endif
#ifndef KNOB_PIN_DT
#define KNOB_PIN_DT KNOB_DEFAULT_DT
#endif
#ifndef KNOB_PIN_SW
#define KNOB_PIN_SW KNOB_DEFAULT_SW
#endif

// ---- Settings --------------------------------------------------------------------

struct KnobAction {
  const char* key;
  const char* label;
};
static const KnobAction KNOB_ACTIONS[] = {
    {"none", "Do nothing"},
    {"toggle", "Toggle on / off"},
    {"full", "Full brightness (100%)"},
    {"night", "Night light (dim level below)"},
    {"next", "Switch knob to next bulb"},
    {"allon", "Turn ALL lights on"},
    {"alloff", "Turn ALL lights off"},
};
static const int KNOB_ACTION_COUNT = sizeof(KNOB_ACTIONS) / sizeof(KNOB_ACTIONS[0]);

struct KnobSettings {
  int slowStep = 2;      // % per click when turning slowly
  int fastStep = 10;     // % per click when spinning fast
  bool reverse = false;  // swap direction
  bool turnOn = true;    // turning up while off switches the light on
  int stepsPerDetent = 4;
  String click = "toggle";
  String dbl = "none";  // "none" = single clicks fire instantly (no double-click wait)
  String hold = "full";
  int holdMs = 600;
  int nightPct = 10;
  int guardMs = 250;     // ignore a new press this soon after a click fired
  bool allBulbs = true;  // true: every bulb, incl. ones added later. false: only `targets`
  String targets;        // comma-separated bulb ids picked on the Knob page
};

static KnobSettings g_knob;
// Plain copies for the button task (Strings aren't safe to read across tasks).
static volatile bool g_knobDblOn = false, g_knobHoldOn = true;
static volatile int g_knobHoldMs = 600;
static volatile int g_knobGuardMs = 250;

static void knobApplyFlags() {
  g_knobDblOn = g_knob.dbl != "none";
  g_knobHoldOn = g_knob.hold != "none";
  g_knobHoldMs = g_knob.holdMs;
  g_knobGuardMs = g_knob.guardMs;
}

static void knobLoadSettings() {
  Preferences p;
  p.begin("knob", true);
  g_knob.slowStep = p.getInt("slow", 2);
  g_knob.fastStep = p.getInt("fast", 10);
  g_knob.reverse = p.getBool("rev", false);
  g_knob.turnOn = p.getBool("turnon", true);
  g_knob.stepsPerDetent = p.getInt("spd", 4);
  g_knob.click = p.getString("click", "toggle");
  g_knob.dbl = p.getString("dbl", "none");
  g_knob.hold = p.getString("hold", "full");
  g_knob.holdMs = p.getInt("holdms", 600);
  g_knob.nightPct = p.getInt("night", 10);
  g_knob.guardMs = p.getInt("guard", 250);
  g_knob.targets = p.getString("targets", "");
  g_knob.allBulbs = p.getBool("all", g_knob.targets.isEmpty());
  p.end();
  knobApplyFlags();
}

static void knobSaveSettings() {
  Preferences p;
  p.begin("knob", false);
  p.putInt("slow", g_knob.slowStep);
  p.putInt("fast", g_knob.fastStep);
  p.putBool("rev", g_knob.reverse);
  p.putBool("turnon", g_knob.turnOn);
  p.putInt("spd", g_knob.stepsPerDetent);
  p.putString("click", g_knob.click);
  p.putString("dbl", g_knob.dbl);
  p.putString("hold", g_knob.hold);
  p.putInt("holdms", g_knob.holdMs);
  p.putInt("night", g_knob.nightPct);
  p.putInt("guard", g_knob.guardMs);
  p.putString("targets", g_knob.targets);
  p.putBool("all", g_knob.allBulbs);
  p.end();
  knobApplyFlags();
}

// ---- Input side (ISR + task) ----------------------------------------------------

enum KnobEvent : uint8_t { KNOB_CLICK = 1, KNOB_DOUBLE, KNOB_HOLD };

static portMUX_TYPE g_knobMux = portMUX_INITIALIZER_UNLOCKED;
static volatile int32_t g_knobPendingPct = 0;  // brightness change waiting to be applied
static volatile int32_t g_knobDetents = 0;     // raw counter, for the live display
static volatile uint8_t g_encState = 3;
static volatile int8_t g_encAcc = 0;
static volatile int64_t g_lastDetentUs = 0;
static QueueHandle_t g_knobQueue = nullptr;

// Step size from the time between clicks: >=150 ms -> slowStep, <=30 ms -> fastStep.
static int IRAM_ATTR knobStepFor(int64_t dtMs) {
  const int slow = g_knob.slowStep, fast = max(g_knob.fastStep, g_knob.slowStep);
  if (dtMs >= 150) return slow;
  if (dtMs <= 30) return fast;
  return slow + (int)((fast - slow) * (150 - dtMs) / 120);
}

static void IRAM_ATTR knobEncoderIsr() {
  static const int8_t TABLE[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};
  const uint8_t s = (digitalRead(KNOB_PIN_CLK) << 1) | digitalRead(KNOB_PIN_DT);
  portENTER_CRITICAL_ISR(&g_knobMux);
  g_encAcc += TABLE[(g_encState << 2) | s];
  g_encState = s;
  const bool rest = s == 3 || (g_knob.stepsPerDetent == 2 && s == 0);
  if (rest) {
    const int half = g_knob.stepsPerDetent / 2;
    int dir = g_encAcc >= half ? 1 : (g_encAcc <= -half ? -1 : 0);
    g_encAcc = 0;
    if (dir) {
      if (g_knob.reverse) dir = -dir;
      const int64_t now = esp_timer_get_time();
      const int64_t dtMs = (now - g_lastDetentUs) / 1000;
      g_lastDetentUs = now;
      g_knobPendingPct += dir * knobStepFor(dtMs);
      g_knobDetents += dir;
    }
  }
  portEXIT_CRITICAL_ISR(&g_knobMux);
}

static void knobButtonTask(void*) {
  bool stable = false, lastRaw = false, waitingSecond = false, holdFired = false, ignoring = false;
  uint32_t changedAt = 0, pressedAt = 0, releasedAt = 0, lastFireMs = 0;
  auto fire = [&](KnobEvent e) {
    xQueueSend(g_knobQueue, &e, 0);
    lastFireMs = millis();
  };
  for (;;) {
    const uint32_t now = millis();
    const bool raw = digitalRead(KNOB_PIN_SW) == LOW;
    if (raw != lastRaw) {
      lastRaw = raw;
      changedAt = now;
    }
    // Debounce: the contact must stay put for 30 ms before it counts as a press/release.
    if (raw != stable && now - changedAt >= 30) {
      stable = raw;
      if (stable) {  // ---- pressed
        pressedAt = now;
        holdFired = false;
        int64_t lastTurnUs;
        portENTER_CRITICAL(&g_knobMux);
        lastTurnUs = g_lastDetentUs;
        portEXIT_CRITICAL(&g_knobMux);
        // Ignore the press if it's a stray re-press right after a click fired (click
        // guard), or if the knob is being turned (cheap knobs jiggle the switch).
        const bool tooSoon =
            !waitingSecond && lastFireMs && now - lastFireMs < (uint32_t)g_knobGuardMs;
        const bool turning = lastTurnUs && esp_timer_get_time() - lastTurnUs < 150000;
        ignoring = tooSoon || turning;
      } else if (ignoring) {  // ---- released an ignored press
        ignoring = false;
      } else if (!holdFired) {  // ---- released a real press
        if (!g_knobDblOn) {
          fire(KNOB_CLICK);
        } else if (waitingSecond) {
          waitingSecond = false;
          fire(KNOB_DOUBLE);
        } else {
          waitingSecond = true;
          releasedAt = now;
        }
      }
    }
    if (stable && !ignoring && !holdFired && g_knobHoldOn &&
        now - pressedAt >= (uint32_t)g_knobHoldMs) {
      holdFired = true;
      waitingSecond = false;
      fire(KNOB_HOLD);
    }
    if (waitingSecond && !stable && now - releasedAt > 300) {
      waitingSecond = false;
      fire(KNOB_CLICK);
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static void knobBegin() {
  knobLoadSettings();
  pinMode(KNOB_PIN_CLK, INPUT_PULLUP);
  pinMode(KNOB_PIN_DT, INPUT_PULLUP);
  pinMode(KNOB_PIN_SW, INPUT_PULLUP);
  g_encState = (digitalRead(KNOB_PIN_CLK) << 1) | digitalRead(KNOB_PIN_DT);
  attachInterrupt(digitalPinToInterrupt(KNOB_PIN_CLK), knobEncoderIsr, CHANGE);
  attachInterrupt(digitalPinToInterrupt(KNOB_PIN_DT), knobEncoderIsr, CHANGE);
  g_knobQueue = xQueueCreate(16, sizeof(KnobEvent));
  xTaskCreate(knobButtonTask, "knobBtn", 3072, nullptr, 2, nullptr);
  Serial.printf("[knob] CLK=GPIO%d DT=GPIO%d SW=GPIO%d\n", KNOB_PIN_CLK, KNOB_PIN_DT, KNOB_PIN_SW);
}

// ---- Output side (main loop) ----------------------------------------------------

static int g_knobFocus = -1;  // -1 = all selected bulbs, else index into the selected list
static uint32_t g_knobLastUseMs = 0;
static int g_knobLevel = 0;  // brightness the knob is driving (0 = off)
static bool g_knobDirty = false;
static uint32_t g_knobLastSendMs = 0, g_knobLastTurnMs = 0;
static String g_knobLastInput = "nothing yet";

struct KnobRestore {
  int bulb;
  bool on;
  int dim;
  uint32_t at;
};
static KnobRestore g_knobRestore[MAX_BULBS];
static int g_knobRestoreCount = 0;

static bool knobIsSelected(const Bulb& b) {
  if (g_knob.allBulbs) return true;
  return ("," + g_knob.targets + ",").indexOf("," + b.cfg.id + ",") >= 0;
}

// Bulbs the knob acts on right now (selection + "next bulb" focus).
static int knobTargets(int* out) {
  int sel[MAX_BULBS], n = 0;
  for (int i = 0; i < g_bulbCount; i++)
    if (knobIsSelected(g_bulbs[i])) sel[n++] = i;
  if (g_knobFocus >= n) g_knobFocus = -1;
  if (g_knobFocus >= 0) {
    out[0] = sel[g_knobFocus];
    return 1;
  }
  memcpy(out, sel, n * sizeof(int));
  return n;
}

static String knobTargetLabel() {
  int t[MAX_BULBS];
  int n = knobTargets(t);
  if (!n) return g_knob.allBulbs ? "no bulbs found yet" : "no bulbs picked (see Knob settings)";
  if (g_knobFocus < 0 && g_knob.allBulbs) return "all lights";
  String s;
  for (int i = 0; i < n; i++) s += (i ? ", " : "") + g_bulbs[t[i]].cfg.name;
  return s;
}

static int knobCurrentLevel(const int* t, int n) {
  for (int i = 0; i < n; i++) {
    const Bulb& b = g_bulbs[t[i]];
    if (b.online && b.on) return max(1, b.dim);
  }
  return 0;
}

static void knobFlash(const int* t, int n) {  // quick blink so you can see which bulb is selected
  for (int i = 0; i < n && g_knobRestoreCount < MAX_BULBS; i++) {
    Bulb& b = g_bulbs[t[i]];
    if (!b.online) continue;
    g_knobRestore[g_knobRestoreCount++] = {t[i], b.on, b.dim, millis() + 450};
    if (b.on) bulbSet(b, 1, b.dim > 30 ? 5 : 100);
    else bulbSet(b, 1, -1);
  }
}

static void knobRunAction(const String& action) {
  int t[MAX_BULBS];
  int n = knobTargets(t);
  if (action == "toggle") {
    const bool anyOn = knobCurrentLevel(t, n) > 0;
    for (int i = 0; i < n; i++) bulbSet(g_bulbs[t[i]], anyOn ? 0 : 1, -1);
  } else if (action == "full") {
    for (int i = 0; i < n; i++) bulbSet(g_bulbs[t[i]], 1, 100);
  } else if (action == "night") {
    for (int i = 0; i < n; i++) bulbSet(g_bulbs[t[i]], 1, g_knob.nightPct);
  } else if (action == "allon" || action == "alloff") {
    for (int i = 0; i < g_bulbCount; i++) bulbSet(g_bulbs[i], action == "allon" ? 1 : 0, -1);
  } else if (action == "next") {
    int sel = 0;
    for (int i = 0; i < g_bulbCount; i++) sel += knobIsSelected(g_bulbs[i]);
    g_knobFocus = (g_knobFocus + 1 < sel && sel > 1) ? g_knobFocus + 1 : -1;
    n = knobTargets(t);
    Serial.printf("[knob] now controlling: %s\n", knobTargetLabel().c_str());
    knobFlash(t, n);
  }
  g_knobLevel = knobCurrentLevel(t, n);
}

static void knobLoop() {
  const uint32_t now = millis();

  // Restore bulbs after a "which bulb is selected" blink.
  for (int i = 0; i < g_knobRestoreCount;) {
    if ((int32_t)(now - g_knobRestore[i].at) >= 0) {
      KnobRestore r = g_knobRestore[i];
      bulbSet(g_bulbs[r.bulb], r.on ? 1 : 0, r.on ? r.dim : -1);
      g_knobRestore[i] = g_knobRestore[--g_knobRestoreCount];
    } else {
      i++;
    }
  }

  // Button events
  KnobEvent e;
  while (g_knobQueue && xQueueReceive(g_knobQueue, &e, 0) == pdTRUE) {
    const String& action = e == KNOB_CLICK ? g_knob.click : e == KNOB_DOUBLE ? g_knob.dbl : g_knob.hold;
    g_knobLastInput = String(e == KNOB_CLICK ? "click" : e == KNOB_DOUBLE ? "double click" : "hold") +
                      " → " + action;
    g_knobLastUseMs = now;
    knobRunAction(action);
  }

  // Rotation
  int32_t delta;
  portENTER_CRITICAL(&g_knobMux);
  delta = g_knobPendingPct;
  g_knobPendingPct = 0;
  portEXIT_CRITICAL(&g_knobMux);
  if (delta) {
    int t[MAX_BULBS];
    int n = knobTargets(t);
    if (now - g_knobLastTurnMs > 1000) g_knobLevel = knobCurrentLevel(t, n);  // resync
    g_knobLastTurnMs = g_knobLastUseMs = now;
    if (g_knobLevel == 0) {
      if (g_knob.turnOn && delta > 0) g_knobLevel = constrain(delta, 1, 100);
    } else {
      g_knobLevel = constrain(g_knobLevel + (int)delta, 1, 100);
    }
    if (g_knobLevel) g_knobDirty = true;
    g_knobLastInput = String("turned ") + (delta > 0 ? "+" : "") + delta + "% → " +
                      (g_knobLevel ? String(g_knobLevel) + "%" : String("(light off, ignored)"));
  }
  // Send at most ~10 updates/second so a fast spin doesn't flood the bulbs.
  if (g_knobDirty && now - g_knobLastSendMs >= 100) {
    int t[MAX_BULBS];
    int n = knobTargets(t);
    for (int i = 0; i < n; i++) bulbSet(g_bulbs[t[i]], -1, g_knobLevel);
    g_knobDirty = false;
    g_knobLastSendMs = now;
  }

  // After 30 s idle, a "next bulb" selection goes back to controlling all selected bulbs.
  if (g_knobFocus >= 0 && now - g_knobLastUseMs > 30000) {
    g_knobFocus = -1;
    Serial.println("[knob] back to controlling all selected bulbs");
  }
}
