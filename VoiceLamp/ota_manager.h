#pragma once

#include <Arduino.h>
#include <stdio.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "1.0.0"
#endif

// Public GitHub Releases endpoint. The latest Release must contain manifest.json.
static const char* VOICELAMP_OTA_MANIFEST_URL =
  "https://github.com/pannawat05/voice_lamp/releases/latest/download/manifest.json";
static const char* VOICELAMP_OTA_DEVICE = "voicelamp-esp32-s3";
static const uint32_t VOICELAMP_OTA_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL;
static const size_t VOICELAMP_OTA_MAX_MANIFEST_BYTES = 4096;
static const size_t VOICELAMP_OTA_CHUNK_SIZE = 1024;

static unsigned long voicelampOtaLastCheck = 0;
static bool voicelampOtaBusy = false;

static bool voicelampIsNewerVersion(const String& remote, const String& local) {
  unsigned long r1 = 0, r2 = 0, r3 = 0;
  unsigned long l1 = 0, l2 = 0, l3 = 0;
  if (sscanf(remote.c_str(), "%lu.%lu.%lu", &r1, &r2, &r3) < 1) return false;
  if (sscanf(local.c_str(), "%lu.%lu.%lu", &l1, &l2, &l3) < 1) return false;
  if (r1 != l1) return r1 > l1;
  if (r2 != l2) return r2 > l2;
  return r3 > l3;
}

static String voicelampSha256ToHex(const uint8_t digest[32]) {
  static const char hex[] = "0123456789abcdef";
  String output;
  output.reserve(64);
  for (size_t i = 0; i < 32; ++i) {
    output += hex[(digest[i] >> 4) & 0x0F];
    output += hex[digest[i] & 0x0F];
  }
  return output;
}

static bool voicelampFetchManifest(String& version, String& firmwareUrl, String& expectedSha) {
  WiFiClientSecure client;

  // NOTE: setInsecure is a bootstrap/testing compromise, not production-grade TLS.
  // Replace with certificate validation or signed firmware before public deployment.
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, VOICELAMP_OTA_MANIFEST_URL)) {
    Serial.println("[OTA] Cannot initialize manifest HTTPS");
    return false;
  }

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[OTA] Manifest HTTP error: %d\n", code);
    http.end();
    return false;
  }

  const int contentLength = http.getSize();
  if (contentLength <= 0 || contentLength > (int)VOICELAMP_OTA_MAX_MANIFEST_BYTES) {
    Serial.println("[OTA] Invalid manifest size");
    http.end();
    return false;
  }

  String payload = http.getString();
  http.end();
  if (payload.length() == 0 || payload.length() > VOICELAMP_OTA_MAX_MANIFEST_BYTES) {
    Serial.println("[OTA] Empty or oversized manifest");
    return false;
  }

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, payload);
  if (error) {
    Serial.printf("[OTA] Manifest JSON error: %s\n", error.c_str());
    return false;
  }

  const char* device = doc["device"] | "";
  version = doc["version"] | "";
  firmwareUrl = doc["firmware_url"] | "";
  expectedSha = doc["sha256"] | "";

  if (String(device) != VOICELAMP_OTA_DEVICE || version.length() == 0 ||
      firmwareUrl.length() == 0 || expectedSha.length() != 64) {
    Serial.println("[OTA] Manifest fields are invalid or device does not match");
    return false;
  }

  if (!firmwareUrl.startsWith("https://")) {
    Serial.println("[OTA] Refusing non-HTTPS firmware URL");
    return false;
  }

  expectedSha.toLowerCase();
  return true;
}

static bool voicelampDownloadAndInstall(const String& firmwareUrl, const String& expectedSha) {
  const esp_partition_t* nextPartition = esp_ota_get_next_update_partition(nullptr);
  if (nextPartition == nullptr) {
    Serial.println("[OTA] No OTA update partition found. Check Partition Scheme.");
    return false;
  }

  WiFiClientSecure client;
  // NOTE: See TLS warning in voicelampFetchManifest().
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, firmwareUrl)) {
    Serial.println("[OTA] Cannot initialize firmware HTTPS");
    return false;
  }

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[OTA] Firmware HTTP error: %d\n", code);
    http.end();
    return false;
  }

  const int imageSize = http.getSize();
  if (imageSize <= 0 || (size_t)imageSize > nextPartition->size) {
    Serial.printf("[OTA] Invalid firmware size: %d; OTA slot: %u\n",
                  imageSize, (unsigned int)nextPartition->size);
    http.end();
    return false;
  }

  if (!Update.begin((size_t)imageSize, U_FLASH)) {
    Serial.printf("[OTA] Update.begin failed: %s\n", Update.errorString());
    http.end();
    return false;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  if (mbedtls_sha256_starts_ret(&sha, 0) != 0) {
    Serial.println("[OTA] SHA-256 initialization failed");
    mbedtls_sha256_free(&sha);
    Update.abort();
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buffer[VOICELAMP_OTA_CHUNK_SIZE];
  size_t written = 0;
  unsigned long lastDataAt = millis();
  bool failed = false;

  Serial.printf("[OTA] Downloading %d bytes...\n", imageSize);
  while (written < (size_t)imageSize) {
    const size_t availableBytes = stream->available();
    if (availableBytes == 0) {
      if (!http.connected() && !stream->available()) {
        failed = true;
        Serial.println("[OTA] Connection closed before download completed");
        break;
      }
      if (millis() - lastDataAt > 30000UL) {
        failed = true;
        Serial.println("[OTA] Download timeout");
        break;
      }
      delay(2);
      continue;
    }

    const size_t remaining = (size_t)imageSize - written;
    const size_t toRead = min((size_t)sizeof(buffer), min(availableBytes, remaining));
    const int bytesRead = stream->readBytes(buffer, toRead);
    if (bytesRead <= 0) continue;
    lastDataAt = millis();

    if (Update.write(buffer, (size_t)bytesRead) != (size_t)bytesRead) {
      failed = true;
      Serial.printf("[OTA] Flash write failed: %s\n", Update.errorString());
      break;
    }

    if (mbedtls_sha256_update_ret(&sha, buffer, (size_t)bytesRead) != 0) {
      failed = true;
      Serial.println("[OTA] SHA-256 update failed");
      break;
    }

    written += (size_t)bytesRead;
    if ((written % (32 * 1024)) < (size_t)bytesRead || written == (size_t)imageSize) {
      Serial.printf("[OTA] Progress: %u/%u bytes\n",
                    (unsigned int)written, (unsigned int)imageSize);
    }
  }

  uint8_t digest[32];
  if (!failed && mbedtls_sha256_finish_ret(&sha, digest) != 0) {
    failed = true;
    Serial.println("[OTA] SHA-256 finalization failed");
  }
  mbedtls_sha256_free(&sha);
  http.end();

  if (failed || written != (size_t)imageSize) {
    Update.abort();
    return false;
  }

  const String actualSha = voicelampSha256ToHex(digest);
  if (!actualSha.equalsIgnoreCase(expectedSha)) {
    Serial.println("[OTA] SHA-256 mismatch. Update cancelled.");
    Update.abort();
    return false;
  }

  Serial.println("[OTA] SHA-256 verified");
  if (!Update.end()) {
    Serial.printf("[OTA] Update.end failed: %s\n", Update.errorString());
    return false;
  }

  if (!Update.isFinished()) {
    Serial.println("[OTA] Firmware image is incomplete");
    return false;
  }

  Serial.println("[OTA] Update successful. Restarting...");
  delay(800);
  ESP.restart();
  return true;
}

static bool otaCheckForUpdate(bool forceCheck = false) {
  if (voicelampOtaBusy) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  const unsigned long now = millis();
  if (!forceCheck && voicelampOtaLastCheck != 0 &&
      now - voicelampOtaLastCheck < VOICELAMP_OTA_INTERVAL_MS) {
    return false;
  }
  voicelampOtaLastCheck = now;
  voicelampOtaBusy = true;

  Serial.printf("[OTA] Current firmware: %s\n", FIRMWARE_VERSION);
  String remoteVersion, firmwareUrl, expectedSha;
  if (!voicelampFetchManifest(remoteVersion, firmwareUrl, expectedSha)) {
    voicelampOtaBusy = false;
    return false;
  }

  Serial.printf("[OTA] Latest firmware: %s\n", remoteVersion.c_str());
  if (!voicelampIsNewerVersion(remoteVersion, FIRMWARE_VERSION)) {
    Serial.println("[OTA] Firmware is up to date");
    voicelampOtaBusy = false;
    return false;
  }

  Serial.println("[OTA] New firmware found");
  const bool result = voicelampDownloadAndInstall(firmwareUrl, expectedSha);
  voicelampOtaBusy = false;
  return result;
}
