// ESP32 AiDot light controller
// ---------------------------------------------------------------------------
// A stripped-down, standalone port of Home Assistant's `aidot` integration
// (homeassistant/components/aidot + python-aidot 0.3.59): on/off + brightness only.
//
// First boot: join the open Wi-Fi "ESP32"; a setup page pops up (or go to http://192.168.4.1/).
// Enter your Wi-Fi + AiDot app login. After that, open http://<ESP32's IP>/ (port 80)
// in a browser on your home Wi-Fi — the setup page and serial monitor show the IP.
//
// The AiDot cloud is only used to fetch each bulb's key; control is local (LAN).
// ---------------------------------------------------------------------------

#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#include "aidot_bulb.h"
#include "aidot_cloud.h"
#include "countries.h"
#include "knob.h"
#include "web_pages.h"

static const char* HOSTNAME = "aidot";
static const char* AP_SSID = "ESP32";  // open network, no password, only while setting up

struct Settings {
  String wifiSsid, wifiPass, email, password, country;
};

static Settings g_cfg;
static Preferences g_prefs;
static WebServer g_server(80);
static DNSServer g_dns;

static bool g_portal = false;
static uint32_t g_portalIdleRebootAt = 0;  // retry saved Wi-Fi if nobody uses the portal
static uint32_t g_rebootAt = 0;
static String g_status;      // banner shown on the control page
static String g_wifiChoices; // <option>s from the last Wi-Fi scan

// Portal "join Wi-Fi" progress: 0 idle, 1 trying, 2 connected, 3 failed
static int g_joinState = 0;
static uint32_t g_joinStartMs = 0;

// Fail-safes
static const uint32_t WDT_TIMEOUT_MS = 90000;       // loop frozen this long -> reboot
static const uint32_t WIFI_LOST_REBOOT_MS = 120000; // Wi-Fi gone this long -> reboot (then setup network)
static const uint32_t MIN_FREE_HEAP = 16000;        // memory nearly gone -> reboot
static const uint32_t CRASH_LOOP_LIMIT = 3;         // this many crashes in a row -> safe mode
static uint32_t g_wifiDownSince = 0, g_wifiRetryAt = 0;
static uint32_t g_cloudRetryAt = 0, g_cloudRetryGap = 300000;
static bool g_safeMode = false;
// Survives a crash/watchdog reset (but not power-off), so we can spot a boot loop.
RTC_NOINIT_ATTR static uint32_t g_crashMagic, g_crashCount;

// ------------------------------------------------------------------ storage

static void loadSettings() {
  g_prefs.begin("aidot", true);
  g_cfg.wifiSsid = g_prefs.getString("ssid", "");
  g_cfg.wifiPass = g_prefs.getString("wpass", "");
  g_cfg.email = g_prefs.getString("email", "");
  g_cfg.password = g_prefs.getString("apass", "");
  g_cfg.country = g_prefs.getString("cc", "US");
  g_userId = g_prefs.getString("uid", "");
  String bulbs = g_prefs.getString("bulbs", "");
  g_prefs.end();

  g_bulbCount = 0;
  JsonDocument d;
  if (bulbs.length() && !deserializeJson(d, bulbs)) {
    for (JsonObjectConst o : d.as<JsonArrayConst>()) {
      if (g_bulbCount >= MAX_BULBS) break;
      BulbConfig c;
      c.id = o["i"] | "";
      c.name = o["n"] | "";
      c.modelId = o["m"] | "";
      c.aesKey = o["k"] | "";
      c.password = o["p"] | "";
      c.ip = o["ip"] | "";
      c.simpleVersion = o["s"] | false;
      bulbInit(g_bulbs[g_bulbCount++], c);
    }
  }
}

static void saveSettings() {
  g_prefs.begin("aidot", false);
  g_prefs.putString("ssid", g_cfg.wifiSsid);
  g_prefs.putString("wpass", g_cfg.wifiPass);
  g_prefs.putString("email", g_cfg.email);
  g_prefs.putString("apass", g_cfg.password);
  g_prefs.putString("cc", g_cfg.country);
  g_prefs.end();
}

static void saveBulbs() {
  JsonDocument d;
  JsonArray a = d.to<JsonArray>();
  for (int i = 0; i < g_bulbCount; i++) {
    const BulbConfig& c = g_bulbs[i].cfg;
    JsonObject o = a.add<JsonObject>();
    o["i"] = c.id;
    o["n"] = c.name;
    o["m"] = c.modelId;
    o["k"] = c.aesKey;
    o["p"] = c.password;
    o["ip"] = c.ip;
    o["s"] = c.simpleVersion;
  }
  String s;
  serializeJson(d, s);
  g_prefs.begin("aidot", false);
  g_prefs.putString("uid", g_userId);
  g_prefs.putString("bulbs", s);
  g_prefs.end();
}

static void forgetBulbs() {
  bulbsDisconnectAll();
  g_bulbCount = 0;
  g_prefs.begin("aidot", false);
  g_prefs.remove("bulbs");
  g_prefs.remove("uid");
  g_prefs.end();
}

// ------------------------------------------------------------------ cloud sync

static bool syncFromCloud() {
  if (!g_cfg.email.length() || !g_cfg.password.length()) {
    g_status = "No AiDot account set up yet — open Settings.";
    return false;
  }
  CloudResult r = cloudFetchBulbs(g_cfg.country, g_cfg.email, g_cfg.password);
  if (!r.ok) {
    g_status = r.error;
    Serial.println("[cloud] " + r.error);
    return false;
  }
  bulbsDisconnectAll();
  g_userId = r.userId;
  g_bulbCount = 0;
  for (const BulbConfig& c : r.bulbs) bulbInit(g_bulbs[g_bulbCount++], c);
  saveBulbs();
  g_status = g_bulbCount ? "" : "Signed in, but this AiDot account has no lights.";
  Serial.printf("[cloud] %d light(s) saved\n", g_bulbCount);
  discoveryRestart();
  return true;
}

// ------------------------------------------------------------------ web pages

static void sendSetupPage() {
  String h = pageHead("AiDot Setup");
  h.reserve(9000);
  h += F("<h1>Setup</h1><form method=\"post\" action=\"/save\">");
  h += F("<label>Wi-Fi network</label><input type=\"text\" name=\"ssid\" list=\"nets\" required value=\"");
  h += htmlEscape(g_cfg.wifiSsid);
  h += F("\"><datalist id=\"nets\">");
  h += g_wifiChoices;
  h += F("</datalist><label>Wi-Fi password</label><input type=\"password\" name=\"wpass\" placeholder=\"");
  h += g_cfg.wifiPass.length() ? F("(unchanged)") : F("");
  h += F("\"><p class=\"hint\">2.4 GHz networks only — the ESP32 can't see 5 GHz.</p>");

  h += F("<label>AiDot app email</label><input type=\"email\" name=\"email\" required value=\"");
  h += htmlEscape(g_cfg.email);
  h += F("\"><label>AiDot app password</label><input type=\"password\" name=\"apass\" placeholder=\"");
  h += g_cfg.password.length() ? F("(unchanged)") : F("");
  h += F("\"><label>Country (same as in the AiDot app)</label><select name=\"cc\">");
  for (int i = 0; i < COUNTRY_COUNT; i++) {
    h += F("<option value=\"");
    h += COUNTRIES[i].code;
    h += g_cfg.country.equalsIgnoreCase(COUNTRIES[i].code) ? F("\" selected>") : F("\">");
    h += COUNTRIES[i].name;
    h += F("</option>");
  }
  h += F("</select><button class=\"primary\" type=\"submit\">Save &amp; connect</button></form>");
  h += F("<footer>");
  if (!g_portal) h += F("<a class=\"btn\" href=\"/\">&larr; Back to lights</a>");
  h += F("<form method=\"post\" action=\"/reset\" onsubmit=\"return confirm('Erase all settings?')\">"
         "<button class=\"danger\" type=\"submit\">Erase everything</button></form></footer>");
  h += F("</main></body></html>");
  g_server.send(200, "text/html", h);
}

static void sendJoinPage() {
  String h = pageHead("Connecting…");
  h += F("<h1>Connecting…</h1><div class=\"card\" id=\"s\">Joining <b>");
  h += htmlEscape(g_cfg.wifiSsid);
  h += F("</b>. Keep this page open (if your phone drops off the <b>ESP32</b> Wi-Fi, rejoin it).</div>"
         "<script>async function p(){try{const j=await (await fetch('/api/join')).json();"
         "const s=document.getElementById('s');"
         "if(j.state==2){s.innerHTML='<b>Connected!</b><br>Rejoin your normal Wi-Fi, then open<br>"
         "<a href=\"http://'+j.ip+'\">http://'+j.ip+'</a><br>or <a href=\"http://aidot.local\">http://aidot.local</a>"
         "<br><br>Bookmark it. The ESP32 restarts in a few seconds.';return}"
         "if(j.state==3){s.innerHTML='<b class=danger>Could not join that Wi-Fi.</b> Check the name/password "
         "(2.4 GHz only). <a href=\"/\">Try again</a>';return}}catch(e){}setTimeout(p,1000)}p()</script>");
  h += F("</main></body></html>");
  g_server.send(200, "text/html", h);
}

static void handleSave() {
  const String ssid = g_server.arg("ssid");
  const String wpass = g_server.arg("wpass");
  const String email = g_server.arg("email");
  const String apass = g_server.arg("apass");
  const String cc = g_server.arg("cc");

  // A blank password field means "keep the saved one" unless the account changed.
  if (wpass.length() || ssid != g_cfg.wifiSsid) g_cfg.wifiPass = wpass;
  const bool accountChanged = !email.equalsIgnoreCase(g_cfg.email) || cc != g_cfg.country;
  if (apass.length() || accountChanged) g_cfg.password = apass;
  if (accountChanged || apass.length()) forgetBulbs();  // re-download on next boot
  g_cfg.wifiSsid = ssid;
  g_cfg.email = email;
  g_cfg.country = cc.length() ? cc : String("US");
  saveSettings();
  Serial.println("[setup] settings saved");

  if (g_portal) {
    // Try the new Wi-Fi while keeping the setup AP up, so we can show the user the IP.
    WiFi.disconnect(false);
    WiFi.begin(g_cfg.wifiSsid.c_str(), g_cfg.wifiPass.c_str());
    g_joinState = 1;
    g_joinStartMs = millis();
    g_portalIdleRebootAt = 0;
    sendJoinPage();
  } else {
    String h = pageHead("Saved");
    h += F("<h1>Saved</h1><div class=\"card\">Restarting… this page will reload in 15 seconds.</div>"
           "<script>setTimeout(()=>location='/',15000)</script></main></body></html>");
    g_server.send(200, "text/html", h);
    g_rebootAt = millis() + 1000;
  }
}

static void handleState() {
  JsonDocument d;
  d["status"] = g_status;
  d["knob"] = knobTargetLabel();
  JsonArray a = d["bulbs"].to<JsonArray>();
  for (int i = 0; i < g_bulbCount; i++) {
    const Bulb& b = g_bulbs[i];
    JsonObject o = a.add<JsonObject>();
    o["name"] = b.cfg.name;
    o["online"] = b.online;
    o["on"] = b.on;
    o["bri"] = max(1, b.dim);
  }
  String s;
  serializeJson(d, s);
  g_server.send(200, "application/json", s);
}

// /api/set?i=<index|all>&on=<0|1>&bri=<1-100>
static void handleSet() {
  const String which = g_server.arg("i");
  const int on = g_server.hasArg("on") ? (g_server.arg("on").toInt() ? 1 : 0) : -1;
  const int bri = g_server.hasArg("bri") ? constrain(g_server.arg("bri").toInt(), 1, 100) : -1;
  if (on < 0 && bri < 0) {
    g_server.send(400, "application/json", "{\"ok\":false,\"error\":\"need on or bri\"}");
    return;
  }
  int done = 0, tried = 0;
  for (int i = 0; i < g_bulbCount; i++) {
    if (which != "all" && which != String(i)) continue;
    tried++;
    if (bulbSet(g_bulbs[i], on, bri)) done++;
  }
  if (!tried) {
    g_server.send(404, "application/json", "{\"ok\":false,\"error\":\"no such bulb\"}");
  } else if (!done) {
    g_server.send(409, "application/json", "{\"ok\":false,\"error\":\"offline\"}");
  } else {
    g_server.send(200, "application/json", "{\"ok\":true}");
  }
}

// ------------------------------------------------------------------ knob settings page

static void addActionSelect(String& h, const char* name, const char* label, const String& current) {
  h += F("<label>");
  h += label;
  h += F("</label><select name=\"");
  h += name;
  h += F("\">");
  for (int i = 0; i < KNOB_ACTION_COUNT; i++) {
    h += F("<option value=\"");
    h += KNOB_ACTIONS[i].key;
    h += current == KNOB_ACTIONS[i].key ? F("\" selected>") : F("\">");
    h += KNOB_ACTIONS[i].label;
    h += F("</option>");
  }
  h += F("</select>");
}

static void addRange(String& h, const char* name, const char* label, int value, int lo, int hi,
                     const char* unit) {
  h += F("<label>");
  h += label;
  h += F(": <b><span id=\"v_");
  h += name;
  h += F("\">");
  h += value;
  h += F("</span>");
  h += unit;
  h += F("</b></label><input type=\"range\" name=\"");
  h += name;
  h += F("\" min=\"");
  h += lo;
  h += F("\" max=\"");
  h += hi;
  h += F("\" value=\"");
  h += value;
  h += F("\" oninput=\"document.getElementById('v_");
  h += name;
  h += F("').textContent=this.value\">");
}

static void sendKnobPage() {
  String h = pageHead("Knob Settings");
  h.reserve(7000);
  h += F("<h1>Knob</h1>");
  if (g_server.hasArg("saved")) h += F("<div class=\"card\">Saved ✓</div>");
  h += F("<div class=\"card\"><b>Live:</b> controls <span id=\"kt\">…</span><br>"
         "Last input: <span id=\"ki\">…</span><p class=\"hint\">Turn or press the knob to test "
         "the wiring. Pins: CLK=GPIO");
  h += KNOB_PIN_CLK;
  h += F(", DT=GPIO");
  h += KNOB_PIN_DT;
  h += F(", SW=GPIO");
  h += KNOB_PIN_SW;
  h += F("</p></div><form method=\"post\" action=\"/knob\">");

  h += F("<div class=\"card\"><b>Bulbs this knob controls</b>"
         "<label style=\"color:inherit\"><input type=\"radio\" name=\"grp\" value=\"all\" onchange=\"g()\"");
  if (g_knob.allBulbs) h += F(" checked");
  h += F("> <b>All my bulbs</b> &mdash; new bulbs join automatically</label>"
         "<label style=\"color:inherit\"><input type=\"radio\" name=\"grp\" value=\"pick\" onchange=\"g()\"");
  if (!g_knob.allBulbs) h += F(" checked");
  h += F("> <b>Only these bulbs:</b></label><div id=\"pick\" style=\"padding-left:24px\">");
  const String picked = "," + g_knob.targets + ",";
  for (int i = 0; i < g_bulbCount; i++) {
    const Bulb& b = g_bulbs[i];
    h += F("<label style=\"color:inherit\"><input type=\"checkbox\" name=\"t\" value=\"");
    h += htmlEscape(b.cfg.id);
    h += picked.indexOf("," + b.cfg.id + ",") >= 0 ? F("\" checked> ") : F("\"> ");
    h += htmlEscape(b.cfg.name);
    h += F("</label>");
  }
  if (!g_bulbCount) h += F("<p class=\"hint\">No bulbs found yet.</p>");
  h += F("</div><p class=\"hint\">The chosen bulbs act as one group: they turn on, off and dim "
         "together.</p></div><script>function g(){const a=document.querySelector('[name=grp][value=all]')"
         ".checked;document.querySelectorAll('#pick input').forEach(c=>c.disabled=a);"
         "document.getElementById('pick').style.opacity=a?.5:1}</script>");

  h += F("<div class=\"card\"><b>Turning</b>");
  addRange(h, "slow", "Step when turning slowly", g_knob.slowStep, 1, 20, "%");
  addRange(h, "fast", "Step when spinning fast", g_knob.fastStep, 1, 50, "%");
  h += F("<p class=\"hint\">Set both the same to turn off speed-based stepping.</p>"
         "<label style=\"color:inherit\"><input type=\"checkbox\" name=\"turnon\" value=\"1\"");
  if (g_knob.turnOn) h += F(" checked");
  h += F("> Turning up while off switches the light on</label>"
         "<label style=\"color:inherit\"><input type=\"checkbox\" name=\"rev\" value=\"1\"");
  if (g_knob.reverse) h += F(" checked");
  h += F("> Reverse direction</label><label>Encoder type</label><select name=\"spd\">"
         "<option value=\"4\"");
  if (g_knob.stepsPerDetent == 4) h += F(" selected");
  h += F(">Normal (KY-040 and most knobs)</option><option value=\"2\"");
  if (g_knob.stepsPerDetent == 2) h += F(" selected");
  h += F(">Half-step (if one click moves 2 steps)</option></select></div>");

  h += F("<div class=\"card\"><b>Button</b>");
  addActionSelect(h, "click", "Single click", g_knob.click);
  addActionSelect(h, "dbl", "Double click", g_knob.dbl);
  h += F("<p class=\"hint\">Leave double click on “Do nothing” so single clicks react instantly.</p>");
  addActionSelect(h, "hold", "Press &amp; hold", g_knob.hold);
  addRange(h, "holdms", "Hold time", g_knob.holdMs, 300, 2000, " ms");
  addRange(h, "guard", "Click guard", g_knob.guardMs, 0, 1000, " ms");
  h += F("<p class=\"hint\">After a click, extra presses this soon are ignored, so an accidental "
         "double tap doesn't toggle twice. Presses while you're turning the knob are ignored too.</p>");
  addRange(h, "night", "Night light level", g_knob.nightPct, 1, 50, "%");
  h += F("</div><button class=\"primary\" type=\"submit\">Save</button></form>"
         "<footer><a class=\"btn\" href=\"/\">&larr; Back to lights</a></footer>"
         "<script>async function k(){try{const j=await (await fetch('/api/knob')).json();"
         "document.getElementById('kt').textContent=j.target;"
         "document.getElementById('ki').textContent=j.last}catch(e){}}k();g();setInterval(k,500)</script>"
         "</main></body></html>");
  g_server.send(200, "text/html", h);
}

static void handleKnobSave() {
  g_knob.allBulbs = g_server.arg("grp") != "pick";
  if (!g_knob.allBulbs) {  // in "all" mode the boxes are disabled, so keep the old picks
    String targets;
    for (int i = 0; i < g_server.args(); i++) {
      if (g_server.argName(i) != "t") continue;
      if (targets.length()) targets += ",";
      targets += g_server.arg(i);
    }
    g_knob.targets = targets;
  }
  g_knob.slowStep = constrain(g_server.arg("slow").toInt(), 1, 20);
  g_knob.fastStep = constrain(g_server.arg("fast").toInt(), 1, 50);
  g_knob.turnOn = g_server.hasArg("turnon");
  g_knob.reverse = g_server.hasArg("rev");
  g_knob.stepsPerDetent = g_server.arg("spd") == "2" ? 2 : 4;
  g_knob.click = g_server.arg("click");
  g_knob.dbl = g_server.arg("dbl");
  g_knob.hold = g_server.arg("hold");
  g_knob.holdMs = constrain(g_server.arg("holdms").toInt(), 300, 2000);
  g_knob.nightPct = constrain(g_server.arg("night").toInt(), 1, 50);
  g_knob.guardMs = constrain(g_server.arg("guard").toInt(), 0, 1000);
  g_knobFocus = -1;
  knobSaveSettings();
  g_server.sendHeader("Location", "/knob?saved=1");
  g_server.send(303, "text/plain", "");
}

static void handleKnobState() {
  JsonDocument d;
  d["target"] = knobTargetLabel();
  d["last"] = g_knobLastInput;
  d["count"] = (int32_t)g_knobDetents;
  String s;
  serializeJson(d, s);
  g_server.send(200, "application/json", s);
}

static void handleRefresh() {
  bool ok = syncFromCloud();
  JsonDocument d;
  d["ok"] = ok;
  d["status"] = g_status;
  d["count"] = g_bulbCount;
  String s;
  serializeJson(d, s);
  g_server.send(ok ? 200 : 502, "application/json", s);
}

static void handleJoin() {
  String s = "{\"state\":" + String(g_joinState) + ",\"ip\":\"" +
             (g_joinState == 2 ? WiFi.localIP().toString() : String("")) + "\"}";
  g_server.send(200, "application/json", s);
}

// Wipe Wi-Fi, AiDot login, bulbs and knob settings.
static void factoryReset() {
  g_prefs.begin("aidot", false);
  g_prefs.clear();
  g_prefs.end();
  g_prefs.begin("knob", false);
  g_prefs.clear();
  g_prefs.end();
}

static void handleReset() {
  factoryReset();
  String h = pageHead("Erased");
  h += F("<h1>Erased</h1><div class=\"card\">Restarting into setup mode. Join the "
         "<b>ESP32</b> Wi-Fi to configure again.</div></main></body></html>");
  g_server.send(200, "text/html", h);
  g_rebootAt = millis() + 1000;
}

static void setupRoutes() {
  g_server.on("/style.css", HTTP_GET, [] {
    g_server.sendHeader("Cache-Control", "max-age=86400");
    g_server.send_P(200, "text/css", PAGE_STYLE);
  });
  g_server.on("/", HTTP_GET, [] {
    if (g_portal) sendSetupPage();
    else g_server.send_P(200, "text/html", PAGE_MAIN);
  });
  g_server.on("/setup", HTTP_GET, sendSetupPage);
  g_server.on("/save", HTTP_POST, handleSave);
  g_server.on("/reset", HTTP_POST, handleReset);
  g_server.on("/api/state", HTTP_GET, handleState);
  g_server.on("/api/set", handleSet);  // GET or POST
  g_server.on("/api/refresh", HTTP_POST, handleRefresh);
  g_server.on("/api/join", HTTP_GET, handleJoin);
  g_server.on("/knob", HTTP_GET, sendKnobPage);
  g_server.on("/knob", HTTP_POST, handleKnobSave);
  g_server.on("/api/knob", HTTP_GET, handleKnobState);
  g_server.onNotFound([] {
    if (g_portal) {  // captive portal: send every unknown URL to the setup page
      g_server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
      g_server.send(302, "text/plain", "");
    } else {
      g_server.send(404, "text/plain", "Not found");
    }
  });
}

// ------------------------------------------------------------------ Wi-Fi

static bool connectWifi() {
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // much snappier TCP to the bulbs
  WiFi.begin(g_cfg.wifiSsid.c_str(), g_cfg.wifiPass.c_str());
  Serial.printf("[wifi] joining '%s'", g_cfg.wifiSsid.c_str());
  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
    Serial.print('.');
  }
  Serial.println();
  return WiFi.status() == WL_CONNECTED;
}

static void startPortal(bool rebootIfIdle) {
  g_portal = true;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  delay(200);

  int n = WiFi.scanNetworks();
  g_wifiChoices = "";
  for (int i = 0; i < n; i++) {
    String ssid = WiFi.SSID(i);
    if (!ssid.length() || g_wifiChoices.indexOf("\"" + htmlEscape(ssid) + "\"") >= 0) continue;
    g_wifiChoices += "<option value=\"" + htmlEscape(ssid) + "\">";
  }
  WiFi.scanDelete();

  g_dns.start(53, "*", WiFi.softAPIP());
  if (rebootIfIdle) g_portalIdleRebootAt = millis() + 180000;
  Serial.printf("[setup] join Wi-Fi '%s' (no password) and open http://%s/\n", AP_SSID,
                WiFi.softAPIP().toString().c_str());
}

// ------------------------------------------------------------------ fail-safes

// Turn the board's own LEDs off. (The red power LED is wired straight to 3.3 V and can't be
// switched by software.)
static void boardLedsOff() {
#if defined(RGB_BUILTIN)
  rgbLedWrite(RGB_BUILTIN, 0, 0, 0);
#elif defined(LED_BUILTIN)
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
#elif defined(CONFIG_IDF_TARGET_ESP32)
  pinMode(2, OUTPUT);  // blue LED on most ESP32 dev boards
  digitalWrite(2, LOW);
#endif
}

// Count crashes in a row. Returns true if we're stuck in a crash loop.
static bool checkCrashLoop() {
  esp_reset_reason_t why = esp_reset_reason();
  bool crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT ||
               why == ESP_RST_WDT || why == ESP_RST_BROWNOUT;
  if (g_crashMagic != 0xA1D07 || !crash) g_crashCount = 0;
  g_crashMagic = 0xA1D07;
  if (crash) {
    g_crashCount++;
    Serial.printf("[safe] restarted after a crash (reason %d), %u in a row\n", (int)why,
                  (unsigned)g_crashCount);
  }
  return g_crashCount >= CRASH_LOOP_LIMIT;
}

static void startWatchdog() {
  esp_task_wdt_config_t c = {};
  c.timeout_ms = WDT_TIMEOUT_MS;
  c.idle_core_mask = 0;
  c.trigger_panic = true;  // panic -> automatic reboot
  if (esp_task_wdt_reconfigure(&c) != ESP_OK) esp_task_wdt_init(&c);
  esp_task_wdt_add(NULL);  // watch the loop task
}

// Hold the board's BOOT button for 5 s at any time -> erase everything, restart in setup mode.
#if defined(CONFIG_IDF_TARGET_ESP32C3) || defined(CONFIG_IDF_TARGET_ESP32C6)
static const int BOOT_BTN = 9;
#else
static const int BOOT_BTN = 0;
#endif
static void bootButtonLoop() {
  static uint32_t downSince = 0;
  if (digitalRead(BOOT_BTN) == LOW) {
    if (!downSince) {
      downSince = millis() | 1;
      Serial.println("[safe] BOOT button held - keep holding 5 s to erase all settings");
    } else if (millis() - downSince > 5000) {
      Serial.println("[safe] erasing all settings and restarting into setup");
      factoryReset();
      delay(200);
      ESP.restart();
    }
  } else {
    downSince = 0;
  }
}

static void failsafeLoop() {
  const uint32_t now = millis();
  esp_task_wdt_reset();
  bootButtonLoop();

  // After 2 minutes of running fine, forget earlier crashes.
  if (g_crashCount && now > 120000) g_crashCount = 0;

  if (ESP.getFreeHeap() < MIN_FREE_HEAP) {
    Serial.println("[safe] memory almost full - restarting");
    delay(100);
    ESP.restart();
  }

  if (g_portal) return;

  // Wi-Fi dropped while running: keep retrying; if it stays down, reboot. If it's still
  // unreachable at boot, the ESP32 setup network comes up (and retries every 3 minutes).
  if (WiFi.status() != WL_CONNECTED) {
    if (!g_wifiDownSince) {
      g_wifiDownSince = now | 1;
      g_wifiRetryAt = now + 10000;
      Serial.println("[wifi] connection lost - retrying");
      bulbsDisconnectAll();
    } else if (now - g_wifiDownSince > WIFI_LOST_REBOOT_MS) {
      Serial.println("[wifi] still down after 2 min - restarting");
      delay(100);
      ESP.restart();
    } else if ((int32_t)(now - g_wifiRetryAt) >= 0) {
      g_wifiRetryAt = now + 15000;
      WiFi.reconnect();
    }
    return;
  }
  if (g_wifiDownSince) {
    Serial.printf("[wifi] back, IP %s\n", WiFi.localIP().toString().c_str());
    g_wifiDownSince = 0;
    discoveryRestart();
  }

  // No bulbs yet (e.g. the AiDot cloud was down at setup): retry, backing off to once an hour.
  if (g_bulbCount == 0 && g_cfg.email.length() && (int32_t)(now - g_cloudRetryAt) >= 0) {
    if (g_cloudRetryAt) {
      Serial.println("[cloud] retrying bulb download");
      syncFromCloud();
      g_cloudRetryGap = min<uint32_t>(g_cloudRetryGap * 2, 3600000);
    }
    g_cloudRetryAt = now + g_cloudRetryGap;
  }
}

// ------------------------------------------------------------------ main

void setup() {
  Serial.begin(115200);
  delay(200);
  boardLedsOff();
  Serial.println("\n=== ESP32 AiDot controller ===");
  pinMode(BOOT_BTN, INPUT_PULLUP);
  g_safeMode = checkCrashLoop();
  loadSettings();
  if (!g_safeMode) knobBegin();

  if (g_safeMode) {
    Serial.println("[safe] crashed several times in a row - starting the setup network only");
    g_status = "The ESP32 kept crashing, so it started in safe mode.";
    startPortal(true);  // goes back to normal after 3 min if nobody connects
  } else if (!g_cfg.wifiSsid.length()) {
    startPortal(false);
  } else if (!connectWifi()) {
    Serial.println("[wifi] couldn't connect — starting setup portal (will retry in 3 min)");
    startPortal(true);
  } else {
    Serial.printf("[wifi] connected, IP %s  ->  http://%s  or  http://%s.local\n",
                  WiFi.localIP().toString().c_str(), WiFi.localIP().toString().c_str(), HOSTNAME);
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
    if (g_bulbCount == 0 || !g_userId.length()) {
      syncFromCloud();
    } else {
      Serial.printf("[setup] %d saved light(s)\n", g_bulbCount);
    }
    discoveryRestart();
  }

  setupRoutes();
  g_server.begin();
  startWatchdog();
}

void loop() {
  failsafeLoop();
  g_server.handleClient();

  if (g_portal) {
    g_dns.processNextRequest();
    if (g_joinState == 1) {
      if (WiFi.status() == WL_CONNECTED) {
        g_joinState = 2;
        Serial.printf("[setup] joined Wi-Fi, IP %s\n", WiFi.localIP().toString().c_str());
        g_rebootAt = millis() + 20000;  // give the page time to show the IP
      } else if (millis() - g_joinStartMs > 20000) {
        g_joinState = 3;
        WiFi.disconnect(false);
      }
    }
    if (g_portalIdleRebootAt && (int32_t)(millis() - g_portalIdleRebootAt) >= 0) {
      if (WiFi.softAPgetStationNum() == 0) ESP.restart();
      g_portalIdleRebootAt = millis() + 60000;
    }
  } else {
    bulbsLoop();
    discoveryLoop();
    knobLoop();
  }

  if (g_rebootAt && (int32_t)(millis() - g_rebootAt) >= 0) {
    delay(100);
    ESP.restart();
  }
  delay(2);
}
