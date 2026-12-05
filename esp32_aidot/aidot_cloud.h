// AiDot cloud: log in and download the bulb list (id, AES key, LAN password).
// Port of the relevant parts of python-aidot's client.py. After this succeeds once
// the bulbs are saved to flash and everything else runs locally on your LAN.
#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <MD5Builder.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <vector>
#if __has_include(<esp_random.h>)
#include <esp_random.h>
#else
#include <esp_system.h>
#endif

#include "aidot_bulb.h"
#include "aidot_crypto.h"
#include "countries.h"

static const char* AIDOT_APP_ID = "1383974540041977857";
// Modulus of AiDot's 1024-bit RSA login key (python-aidot login_const.PUBLIC_KEY_PEM), e = 65537.
static const char* AIDOT_RSA_MODULUS_HEX =
    "ad4009cf0a2f24b0f9d2d43bbacfde8fb0a7cda761a9fdffdb1f096b01da656d"
    "7de9eff4e71a99db24690babcb91c5fe9cc3ebceb614ec66390f085ec26ad46f"
    "4674e373d7dccbbc84d285dae539686325c3e8693181fb416cdfe6a2f9092464"
    "0273b8056afb98a007534413b24285c1b66d269173128d73a5748ff6f746fd05";
static const int AIDOT_WRONG_PASSWORD = 560080;

struct CloudResult {
  bool ok = false;
  String error;
  String userId;
  std::vector<BulbConfig> bulbs;
};

static const Country* findCountry(const String& code) {
  for (int i = 0; i < COUNTRY_COUNT; i++) {
    if (code.equalsIgnoreCase(COUNTRIES[i].code)) return &COUNTRIES[i];
  }
  return nullptr;
}

static void espRandomFill(uint8_t* buf, size_t len) { esp_fill_random(buf, len); }

// base64(RSA_PKCS1v15_encrypt(aidotPublicKey, password)) — what the login API expects.
static String encryptLoginPassword(const String& password) {
  std::vector<uint8_t> modulus;
  aidot_crypto::hexToBytes(AIDOT_RSA_MODULUS_HEX, modulus);
  std::vector<uint8_t> enc = aidot_crypto::rsaEncryptPkcs1(
      modulus.data(), modulus.size(), (const uint8_t*)password.c_str(), password.length(),
      espRandomFill);
  if (enc.empty()) return "";
  return String(aidot_crypto::base64Encode(enc.data(), enc.size()).c_str());
}

static String jsonToString(JsonVariantConst v) {
  if (v.isNull()) return "";
  if (v.is<const char*>()) return v.as<const char*>();
  String s;
  serializeJson(v, s);
  return s;
}

static String cloudErrorText(JsonDocument& doc) {
  for (const char* k : {"desc", "message", "msg"}) {
    if (doc[k].is<const char*>()) return doc[k].as<const char*>();
  }
  return "";
}

// Performs one request and parses the (filtered) JSON reply into `out`.
static bool cloudRequest(const String& url, const String* postBody, const String& token,
                         JsonDocument& filter, JsonDocument& out, int& httpCode, String& err) {
  WiFiClientSecure tls;
  tls.setInsecure();  // password is RSA-encrypted anyway; avoids shipping a CA bundle
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding, so we can stream-parse the body
  http.setTimeout(15000);
  if (!http.begin(tls, url)) {
    err = "Couldn't open " + url;
    return false;
  }
  http.addHeader("Appid", AIDOT_APP_ID);
  http.addHeader("Terminal", "app");
  if (token.length()) http.addHeader("Token", token);
  if (postBody) {
    http.addHeader("Content-Type", "application/json");
    httpCode = http.POST(*postBody);
  } else {
    httpCode = http.GET();
  }
  if (httpCode <= 0) {
    err = "Can't reach the AiDot cloud (" + HTTPClient::errorToString(httpCode) + ")";
    http.end();
    return false;
  }
  DeserializationError e =
      deserializeJson(out, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (e) {
    err = "Unexpected reply from AiDot cloud (HTTP " + String(httpCode) + ")";
    return false;
  }
  return true;
}

static CloudResult cloudFetchBulbs(const String& countryCode, const String& email,
                                   const String& password) {
  CloudResult r;
  const Country* c = findCountry(countryCode);
  if (!c) c = findCountry("US");
  const String base = String("https://prod-") + c->region + "-api.arnoo.com/v35";

  // --- 1. login
  String encPassword = encryptLoginPassword(password);
  if (!encPassword.length()) {
    r.error = "Couldn't encrypt password (too long?)";
    return r;
  }
  MD5Builder md5;
  md5.begin();
  md5.add(WiFi.macAddress());
  md5.calculate();

  JsonDocument body;
  body["countryKey"] = String("region:") + c->name;
  body["username"] = email;
  body["password"] = encPassword;
  body["terminalId"] = md5.toString();
  body["webVersion"] = "0.5.0";
  body["area"] = "Asia/Shanghai";
  body["UTC"] = "UTC+8";
  String bodyStr;
  serializeJson(body, bodyStr);

  JsonDocument filter, login;
  for (const char* k : {"id", "accessToken", "code", "desc", "message", "msg"}) filter[k] = true;
  int code = 0;
  Serial.printf("[cloud] logging in (%s region)\n", c->region);
  if (!cloudRequest(base + "/users/loginWithFreeVerification", &bodyStr, "", filter, login,
                    code, r.error)) {
    return r;
  }
  const String token = login["accessToken"] | "";
  if (code >= 400 || !token.length()) {
    if ((login["code"] | 0) == AIDOT_WRONG_PASSWORD) {
      r.error = "Wrong AiDot email or password (or wrong country).";
    } else {
      String msg = cloudErrorText(login);
      r.error = "AiDot login failed (HTTP " + String(code) + ", code " +
                jsonToString(login["code"]) + (msg.length() ? ": " + msg : "") + ")";
    }
    return r;
  }
  r.userId = jsonToString(login["id"]);

  // --- 2. houses
  JsonDocument houseFilter, houses;
  houseFilter[0]["id"] = true;
  houseFilter[0]["isOwner"] = true;
  if (!cloudRequest(base + "/houses", nullptr, token, houseFilter, houses, code, r.error)) {
    return r;
  }
  if (code >= 400 || !houses.is<JsonArray>()) {
    r.error = "Couldn't list houses (HTTP " + String(code) + ")";
    return r;
  }

  // --- 3. devices in each house we own
  JsonDocument devFilter;
  for (const char* k : {"id", "name", "type", "modelId", "aesKey", "password", "simpleVersion"}) {
    devFilter[0][k] = true;
  }
  devFilter[0]["properties"]["ipAddress"] = true;

  for (JsonVariantConst house : houses.as<JsonArrayConst>()) {
    if (house["isOwner"].is<bool>() && !house["isOwner"].as<bool>()) continue;
    JsonDocument devices;
    String url = base + "/devices?houseId=" + jsonToString(house["id"]);
    if (!cloudRequest(url, nullptr, token, devFilter, devices, code, r.error)) return r;
    if (code >= 400 || !devices.is<JsonArray>()) {
      r.error = "Couldn't list devices (HTTP " + String(code) + ")";
      return r;
    }
    for (JsonVariantConst dev : devices.as<JsonArrayConst>()) {
      if (dev["type"] != "light" || !dev["aesKey"][0].is<const char*>()) continue;
      if ((int)r.bulbs.size() >= MAX_BULBS) break;
      BulbConfig b;
      b.id = jsonToString(dev["id"]);
      b.name = jsonToString(dev["name"]);
      b.modelId = jsonToString(dev["modelId"]);
      b.password = jsonToString(dev["password"]);
      b.aesKey = dev["aesKey"][0].as<const char*>();
      b.ip = jsonToString(dev["properties"]["ipAddress"]);
      b.simpleVersion = !dev["simpleVersion"].isNull();
      if (!b.name.length()) b.name = "Light " + String(r.bulbs.size() + 1);
      Serial.printf("[cloud] found light '%s' (%s)\n", b.name.c_str(), b.modelId.c_str());
      r.bulbs.push_back(b);
    }
  }
  r.ok = true;
  return r;
}
