#pragma once

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_random.h>
#include <mbedtls/md.h>
#include <time.h>

extern const uint8_t rootCaBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootCaBundleEnd[] asm("_binary_x509_crt_bundle_end");

inline bool validDeviceId(const char* id) {
  return id[0] && id[strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")] == '\0';
}

inline void hexEncode(const uint8_t* bytes, size_t length, char* output) {
  constexpr char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < length; ++i) {
    output[i * 2] = digits[bytes[i] >> 4];
    output[i * 2 + 1] = digits[bytes[i] & 0x0f];
  }
  output[length * 2] = '\0';
}

inline bool signRequest(HTTPClient& http, const char* key, const char* method, const String& path, const String& body) {
  const auto* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  uint8_t hash[32];
  if (!md || mbedtls_md(md, reinterpret_cast<const uint8_t*>(body.c_str()), body.length(), hash) != 0) return false;
  char bodyHash[65];
  hexEncode(hash, sizeof(hash), bodyHash);

  const String timestamp(static_cast<unsigned long>(time(nullptr)));
  uint8_t random[16];
  char nonce[33];
  esp_fill_random(random, sizeof(random));
  hexEncode(random, sizeof(random), nonce);
  const String message = timestamp + '\n' + nonce + '\n' + method + '\n' + path + '\n' + bodyHash;
  if (mbedtls_md_hmac(md, reinterpret_cast<const uint8_t*>(key), strlen(key),
                      reinterpret_cast<const uint8_t*>(message.c_str()), message.length(), hash) != 0) return false;
  char signature[65];
  hexEncode(hash, sizeof(hash), signature);
  http.addHeader("X-Device-Timestamp", timestamp);
  http.addHeader("X-Device-Nonce", nonce);
  http.addHeader("X-Device-Alg", "hmac-sha256");
  http.addHeader("X-Device-Signature", signature);
  return true;
}

inline bool requestDobi(const char* key, const String& path, const JsonDocument* payload, JsonDocument* response,
                        const char* apiUrl = "https://dobi.guru") {
  WiFiClientSecure client;
  client.setCACertBundle(rootCaBundleStart, rootCaBundleEnd - rootCaBundleStart);
  client.setHandshakeTimeout(5);
  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(3000);
  String origin(apiUrl);
  if (origin.endsWith("/")) origin.remove(origin.length() - 1);
  if (!http.begin(client, origin + path)) return false;

  String body;
  if (payload) serializeJson(*payload, body);
  const char* method = payload ? "POST" : "GET";
  if (!signRequest(http, key, method, path, body)) return false;
  if (payload) http.addHeader("Content-Type", "application/json");
  const int status = payload ? http.POST(body) : http.GET();
  bool ok = status >= 200 && status < 300;
  if (ok && response) ok = !deserializeJson(*response, http.getString());
  if (!ok || payload) Serial.printf("DOBI %s HTTP %d\n", method, status);
  http.end();
  return ok;
}
