// Local (LAN) control of AiDot bulbs — a C++ port of the parts of python-aidot's
// device_client.py and discover.py that matter for on/off + brightness.
//
// Wire format (TCP port 10000):
//   [0x1E 0xED][int16 msgType][int32 bodyLen][AES-128-ECB(PKCS7(JSON))]   (big endian)
//   msgType 1 = JSON request/response, 2 = heartbeat ping.
// Discovery: AES-256-ECB(JSON) broadcast to UDP 255.255.255.255:6666, bulbs reply
// to the sender with their device id.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <sys/time.h>
#include <time.h>
#include <vector>

#include "aidot_crypto.h"

static const uint16_t BULB_TCP_PORT = 10000;
static const uint16_t DISCOVERY_PORT = 6666;
static const uint16_t DISCOVERY_LOCAL_PORT = 46666;
static const int MAX_BULBS = 12;
// First-generation bulbs have no ping and are polled for state instead.
static const char* GEN1_MODEL = "lk.WIFI-RGBWLight-D0006";

// What we keep from the cloud device list (persisted in flash).
struct BulbConfig {
  String id, name, modelId, password, aesKey, ip;
  bool simpleVersion = false;
};

struct Bulb {
  BulbConfig cfg;
  uint8_t key[32] = {0};
  size_t keyLen = 16;
  bool gen1 = false;

  IPAddress ip;
  bool hasIp = false;
  WiFiClient sock;
  bool loggingIn = false;
  bool online = false;

  bool on = false;
  int dim = 100;  // percent, 1..100

  uint32_t seq = 1;
  int64_t asc = 0;
  uint8_t pingCount = 0;
  uint32_t lastPingMs = 0;
  uint32_t nextConnectMs = 0;
  uint32_t retryDelayMs = 5000;
  std::vector<uint8_t> rx;
};

static Bulb g_bulbs[MAX_BULBS];
static int g_bulbCount = 0;
static String g_userId;
static uint32_t g_loginCounter = 0;

// ---------------------------------------------------------------- helpers

static int64_t epochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static String timestampString() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  struct tm t;
  localtime_r(&tv.tv_sec, &t);
  char buf[40];
  size_t n = strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
  snprintf(buf + n, sizeof(buf) - n, ".%06ld", (long)tv.tv_usec);
  return buf;
}

static String last9Digits(int64_t v) {
  char buf[24];
  snprintf(buf, sizeof(buf), "%lld", (long long)v);
  size_t len = strlen(buf);
  return String(len > 9 ? buf + len - 9 : buf);
}

static void bulbDisconnect(Bulb& b, const char* why) {
  if (b.online || b.loggingIn) {
    Serial.printf("[%s] disconnected: %s\n", b.cfg.name.c_str(), why);
  }
  b.sock.stop();
  b.online = false;
  b.loggingIn = false;
  b.pingCount = 0;
  b.rx.clear();
  b.rx.shrink_to_fit();
  b.nextConnectMs = millis() + b.retryDelayMs;
  b.retryDelayMs = min<uint32_t>(b.retryDelayMs * 2, 60000);
}

static void bulbInit(Bulb& b, const BulbConfig& cfg) {
  b.sock.stop();
  b = Bulb();
  b.cfg = cfg;

  // python-aidot copies the key string into a zeroed 16-byte buffer.
  size_t n = min<size_t>(cfg.aesKey.length(), 32);
  memcpy(b.key, cfg.aesKey.c_str(), n);
  b.keyLen = n <= 16 ? 16 : (n <= 24 ? 24 : 32);

  b.gen1 = cfg.modelId == GEN1_MODEL;
  if (!b.gen1 && cfg.ip.length() && b.ip.fromString(cfg.ip)) b.hasIp = true;
}

static bool bulbSendRaw(Bulb& b, const String& json, int16_t msgType) {
  std::vector<uint8_t> body;
  if (!aesEcbEncrypt(b.key, b.keyLen, (const uint8_t*)json.c_str(), json.length(), body)) {
    bulbDisconnect(b, "encrypt failed");
    return false;
  }
  const uint32_t len = body.size();
  std::vector<uint8_t> pkt(8 + len);
  pkt[0] = 0x1E;
  pkt[1] = 0xED;
  pkt[2] = (uint8_t)(msgType >> 8);
  pkt[3] = (uint8_t)msgType;
  pkt[4] = len >> 24;
  pkt[5] = len >> 16;
  pkt[6] = len >> 8;
  pkt[7] = len;
  memcpy(pkt.data() + 8, body.data(), len);

  if (b.sock.write(pkt.data(), pkt.size()) != pkt.size()) {
    bulbDisconnect(b, "write failed");
    return false;
  }
  return true;
}

// Mirrors DeviceActionRequest.from_params() field-for-field.
static bool bulbSendAction(Bulb& b, const char* method, const JsonDocument& attr) {
  b.seq++;
  char seq[16];
  snprintf(seq, sizeof(seq), "ha93%05lu", (unsigned long)b.seq);
  const bool full = b.cfg.simpleVersion;

  JsonDocument d;
  d["method"] = method;
  d["service"] = "device";
  d["clientId"] = full ? "ha-" + g_userId : String("");
  d["srcAddr"] = "0." + g_userId;
  d["seq"] = seq;
  JsonObject p = d["payload"].to<JsonObject>();
  p["devId"] = full ? b.cfg.id : String("");
  p["parentId"] = full ? b.cfg.id : String("");
  p["userId"] = full ? g_userId : String("");
  p["password"] = full ? b.cfg.password : String("");
  p["attr"] = attr;
  p["channel"] = "tcp";
  p["ascNumber"] = b.asc;
  d["tst"] = epochMs();
  d["deviceId"] = b.cfg.id;

  String out;
  serializeJson(d, out);
  return bulbSendRaw(b, out, 1);
}

static bool bulbRequestState(Bulb& b) {
  JsonDocument attr;
  JsonArray props = attr.to<JsonArray>();
  if (b.gen1) {
    props.add("OnOff");
    props.add("Dimming");
    props.add("RGBW");
    props.add("CCT");
  }
  return bulbSendAction(b, "getDevAttrReq", attr);
}

static void bulbHandleMessage(Bulb& b, const char* json, size_t len) {
  JsonDocument d;
  if (deserializeJson(d, json, len)) return;

  if (b.loggingIn) {
    b.loggingIn = false;
    int code = d["ack"]["code"] | 0;
    if (code != 200) {
      Serial.printf("[%s] login rejected (code %d)\n", b.cfg.name.c_str(), code);
      bulbDisconnect(b, "login rejected");
      return;
    }
    b.asc = (d["payload"]["ascNumber"] | (int64_t)0) + 1;
    b.online = true;
    b.pingCount = 0;
    b.lastPingMs = millis();
    b.retryDelayMs = 5000;
    Serial.printf("[%s] connected at %s\n", b.cfg.name.c_str(), b.ip.toString().c_str());
    bulbRequestState(b);
    return;
  }

  if (d["service"] == "test") return;  // ping reply
  JsonVariant p = d["payload"];
  if (p.isNull()) return;
  int64_t asc = p["ascNumber"] | (int64_t)0;
  if (asc) b.asc = asc;
  JsonVariant attr = p["attr"];
  if (attr.is<JsonObject>()) {
    if (!attr["OnOff"].isNull()) b.on = attr["OnOff"].as<int>() != 0;
    if (!attr["Dimming"].isNull()) b.dim = constrain(attr["Dimming"].as<int>(), 0, 100);
  }
}

// Reads whatever has arrived and processes every complete frame.
static void bulbPump(Bulb& b) {
  uint8_t tmp[512];
  int avail;
  while ((avail = b.sock.available()) > 0) {
    int n = b.sock.read(tmp, min(avail, (int)sizeof(tmp)));
    if (n <= 0) break;
    b.rx.insert(b.rx.end(), tmp, tmp + n);
    b.pingCount = 0;
    if (b.rx.size() > 16384) {
      bulbDisconnect(b, "receive buffer overflow");
      return;
    }
  }

  std::vector<uint8_t> plain;
  while (b.rx.size() >= 8) {
    const uint16_t magic = (b.rx[0] << 8) | b.rx[1];
    const uint32_t size = ((uint32_t)b.rx[4] << 24) | ((uint32_t)b.rx[5] << 16) |
                          ((uint32_t)b.rx[6] << 8) | b.rx[7];
    if (magic != 0x1EED || size > 8192) {
      bulbDisconnect(b, "bad frame");
      return;
    }
    if (b.rx.size() < 8 + size) break;

    bool ok = aesEcbDecrypt(b.key, b.keyLen, b.rx.data() + 8, size, plain);
    b.rx.erase(b.rx.begin(), b.rx.begin() + 8 + size);
    if (!ok) {
      if (b.loggingIn) {
        bulbDisconnect(b, "can't decrypt login reply (wrong key?)");
        return;
      }
      continue;
    }
    bulbHandleMessage(b, (const char*)plain.data(), plain.size());
  }
}

static void bulbConnect(Bulb& b) {
  Serial.printf("[%s] connecting to %s\n", b.cfg.name.c_str(), b.ip.toString().c_str());
  b.sock.stop();
  b.rx.clear();
  if (!b.sock.connect(b.ip, BULB_TCP_PORT, 2000)) {
    Serial.printf("[%s] connect failed\n", b.cfg.name.c_str());
    bulbDisconnect(b, "connect failed");
    return;
  }
  b.sock.setNoDelay(true);
  b.seq = 1;
  b.loggingIn = true;

  JsonDocument d;
  d["service"] = "device";
  d["method"] = "loginReq";
  d["seq"] = last9Digits(epochMs() + g_loginCounter++);
  d["srcAddr"] = g_userId;
  d["deviceId"] = b.cfg.id;
  JsonObject p = d["payload"].to<JsonObject>();
  p["userId"] = g_userId;
  p["password"] = b.cfg.password;
  p["timestamp"] = timestampString();
  p["ascNumber"] = 1;
  String out;
  serializeJson(d, out);
  if (!bulbSendRaw(b, out, 1)) return;

  const uint32_t start = millis();
  while (b.loggingIn && millis() - start < 3000) {
    bulbPump(b);
    if (!b.loggingIn) break;
    if (!b.sock.connected() && !b.sock.available()) {
      bulbDisconnect(b, "closed during login");
      return;
    }
    delay(10);
  }
  if (b.loggingIn) bulbDisconnect(b, "login timed out");
}

// ---------------------------------------------------------------- public API

// onOff: -1 = leave alone, 0 = off, 1 = on. dim: -1 = leave alone, else 1..100.
// Like python-aidot, changing brightness on a light that is off also turns it on.
static bool bulbSet(Bulb& b, int onOff, int dim) {
  if (!b.online) return false;
  JsonDocument attr;
  JsonObject o = attr.to<JsonObject>();
  if (dim >= 0) o["Dimming"] = constrain(dim, 1, 100);
  if (onOff >= 0) o["OnOff"] = onOff ? 1 : 0;
  else if (!b.on) o["OnOff"] = 1;
  if (!bulbSendAction(b, "setDevAttrReq", attr)) return false;

  b.on = onOff >= 0 ? onOff != 0 : true;
  if (dim >= 0) b.dim = constrain(dim, 1, 100);
  return true;
}

static void bulbsDisconnectAll() {
  for (int i = 0; i < g_bulbCount; i++) g_bulbs[i].sock.stop();
}

static void bulbsLoop() {
  const uint32_t now = millis();
  bool triedConnect = false;  // at most one (blocking) connect per loop pass
  for (int i = 0; i < g_bulbCount; i++) {
    Bulb& b = g_bulbs[i];
    if (b.online) {
      bulbPump(b);
      if (!b.online) continue;
      if (!b.sock.connected() && !b.sock.available()) {
        bulbDisconnect(b, "connection closed");
        continue;
      }
      const uint32_t heartbeat = b.gen1 ? 10000 : 30000;
      if (now - b.lastPingMs >= heartbeat) {
        b.lastPingMs = now;
        if (b.pingCount >= 3) {
          bulbDisconnect(b, "not answering pings");
          continue;
        }
        b.pingCount++;
        if (b.gen1) {
          bulbRequestState(b);
        } else {
          bulbSendRaw(b, "{\"service\":\"test\",\"method\":\"pingreq\",\"seq\":\"123456\","
                         "\"srcAddr\":\"123456\",\"payload\":{}}", 2);
        }
      }
    } else if (!triedConnect && b.hasIp && WiFi.isConnected() &&
               (int32_t)(now - b.nextConnectMs) >= 0) {
      triedConnect = true;
      bulbConnect(b);
    }
  }
}

// ---------------------------------------------------------------- discovery

static WiFiUDP g_udp;
static bool g_udpStarted = false;
static uint32_t g_nextDiscoveryMs = 0;
static int g_fastDiscoveries = 5;  // first few broadcasts are 6 s apart

static void discoveryKey(uint8_t key[32]) {
  memset(key, 0, 32);
  memcpy(key, "T54uednca587", 12);
}

static void discoverySend() {
  if (!g_udpStarted) g_udpStarted = g_udp.begin(DISCOVERY_LOCAL_PORT);
  if (!g_udpStarted) return;

  const int64_t ms = epochMs();
  JsonDocument d;
  d["protocolVer"] = "2.0.0";
  d["service"] = "device";
  d["method"] = "devDiscoveryReq";
  d["seq"] = last9Digits(ms + 1);
  d["srcAddr"] = "0." + g_userId;
  d["tst"] = ms;
  JsonObject p = d["payload"].to<JsonObject>();
  p["extends"].to<JsonObject>();
  p["localCtrFlag"] = 1;
  char ts[24];
  snprintf(ts, sizeof(ts), "%lld", (long long)ms);
  p["timestamp"] = ts;
  String json;
  serializeJson(d, json);

  uint8_t key[32];
  discoveryKey(key);
  std::vector<uint8_t> enc;
  if (!aesEcbEncrypt(key, 32, (const uint8_t*)json.c_str(), json.length(), enc)) return;

  IPAddress targets[2] = {IPAddress(255, 255, 255, 255), WiFi.broadcastIP()};
  for (const IPAddress& t : targets) {
    g_udp.beginPacket(t, DISCOVERY_PORT);
    g_udp.write(enc.data(), enc.size());
    g_udp.endPacket();
  }
}

static void discoveryRestart() {
  g_fastDiscoveries = 5;
  g_nextDiscoveryMs = millis();
}

static void discoveryLoop() {
  if (!WiFi.isConnected() || g_bulbCount == 0) return;

  if ((int32_t)(millis() - g_nextDiscoveryMs) >= 0) {
    discoverySend();
    bool anyOffline = false;
    for (int i = 0; i < g_bulbCount; i++) anyOffline |= !g_bulbs[i].online;
    uint32_t interval = g_fastDiscoveries > 0 ? 6000 : (anyOffline ? 60000 : 120000);
    if (g_fastDiscoveries > 0) g_fastDiscoveries--;
    g_nextDiscoveryMs = millis() + interval;
  }

  if (!g_udpStarted) return;
  static uint8_t buf[1536];
  int len;
  while ((len = g_udp.parsePacket()) > 0) {
    int n = g_udp.read(buf, sizeof(buf));
    IPAddress from = g_udp.remoteIP();
    if (n <= 0) continue;

    uint8_t key[32];
    discoveryKey(key);
    std::vector<uint8_t> plain;
    if (!aesEcbDecrypt(key, 32, buf, n, plain)) continue;
    JsonDocument d;
    if (deserializeJson(d, (const char*)plain.data(), plain.size())) continue;
    const char* devId = d["payload"]["devId"];
    if (!devId) continue;

    for (int i = 0; i < g_bulbCount; i++) {
      Bulb& b = g_bulbs[i];
      if (b.cfg.id != devId) continue;
      if (!b.hasIp || b.ip != from) {
        Serial.printf("[%s] found at %s\n", b.cfg.name.c_str(), from.toString().c_str());
        b.ip = from;
        b.hasIp = true;
        if (b.online) bulbDisconnect(b, "IP changed");
        b.retryDelayMs = 5000;
        b.nextConnectMs = millis();
      } else if (!b.online && !b.loggingIn) {
        b.nextConnectMs = min(b.nextConnectMs, millis() + 1000);
      }
    }
  }
}
