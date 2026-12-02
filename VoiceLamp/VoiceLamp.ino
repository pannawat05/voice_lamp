#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <ESP_I2S.h>
#include <math.h>
#include "ota_version.h"
#include "ota_manager.h"

// =================================================
// USER CONFIGURATION
// =================================================

const char* WHISPER_API_URL = "https://YOUR-NGROK-URL.ngrok-free.app/transcribe";
const char* WHISPER_API_KEY = "CHANGE_ME_TO_YOUR_WHISPER_API_KEY";

#define I2S_BCLK 7
#define I2S_WS   18
#define I2S_DIN  6

#define RELAY_PIN 5
#define LED_PIN   4

#define RELAY_ACTIVE_LOW true

#define SAMPLE_RATE 16000
#define RECORD_SECONDS 2
#define BUFFER_SIZE 512

// --- การตั้งค่าสำหรับการรับเสียงระยะ 4 เมตรและเสียงเบา ---
#define MIC_SHIFT_BITS 13       // เพิ่มระดับสัญญาณไมค์ให้รับเสียงพูดเบาได้ดีขึ้น
#define SOFTWARE_GAIN 1.8f      // เพิ่ม gain กลับเพื่อช่วยรับเสียงพูดระยะไกล
#define TRIGGER_MULTIPLIER 2.2f // ลดเกณฑ์ Trigger เพื่อไม่ต้องพูดเสียงดัง
#define MIN_THRESHOLD 200.0f    // ลด threshold ขั้นต่ำ
#define COOLDOWN_MS 3000
#define WHISPER_REQUEST_COOLDOWN_MS 3000 // ป้องกันการส่งซ้ำถี่เกินไป
#define TRIGGER_CONFIRM_BLOCKS 2          // ต้องดังต่อเนื่อง 2 ช่วงก่อนเริ่มบันทึก

#define WIFI_TIMEOUT 15000

// =================================================
// OBJECTS & VARIABLES
// =================================================

I2SClass I2S;
WebServer server(80);
Preferences preferences;

const char* AP_SSID = "VoiceLamp-Setup";
const char* AP_PASSWORD = "12345678";

int32_t samples[BUFFER_SIZE];

const size_t AUDIO_SAMPLES =
  SAMPLE_RATE * RECORD_SECONDS;

const size_t AUDIO_BYTES =
  AUDIO_SAMPLES * sizeof(int16_t);

int16_t* audioBuffer = nullptr;

unsigned long lastTrigger = 0;
unsigned long lastWhisperRequest = 0;
bool whisperRequestSent = false;
uint8_t triggerConfirmCount = 0;

bool portalMode = false;
bool wifiConnected = false;
bool i2sReady = false;
bool serverStarted = false;

unsigned long lastRmsPrint = 0;

String savedSSID = "";

// ตัวแปรสำหรับคำนวณเสียงรบกวนพื้นหลังอัตโนมัติ (Adaptive Noise Floor)
float noiseFloor = 150.0f;

// ตัวแปรสำหรับ High-Pass Filter (ตัดเสียงพัดลม/แอร์ความถี่ต่ำ)
float prevRaw = 0.0f;
float prevFiltered = 0.0f;

// =================================================
// AUDIO PROCESSING HELPER
// =================================================

int16_t processSample(int32_t rawSample) {
  // 1. ขยายสัญญาณจาก 32-bit ให้ดังขึ้นสำหรับระยะ 4 เมตร
  float boosted = (float)(rawSample >> MIC_SHIFT_BITS) * SOFTWARE_GAIN;

  // 2. High-Pass Filter (~200Hz) ตัดเสียงฮัม เสียงแอร์ เสียงพัดลม
  float filtered = 0.92f * (prevFiltered + boosted - prevRaw);
  prevRaw = boosted;
  prevFiltered = filtered;

  // 3. จำกัดค่าไม่ให้เกินขอบเขต 16-bit (ป้องกันเสียงแตก/Clipping)
  return (int16_t)constrain((int32_t)filtered, -32768, 32767);
}

// =================================================
// RELAY
// =================================================

void setRelay(bool on) {
  digitalWrite(
    RELAY_PIN,
    RELAY_ACTIVE_LOW
      ? (on ? LOW : HIGH)
      : (on ? HIGH : LOW)
  );

  digitalWrite(LED_PIN, on ? HIGH : LOW);

  Serial.println(on ? "LAMP ON" : "LAMP OFF");
}

// =================================================
// HTML DASHBOARD
// =================================================

const char DASHBOARD_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Voice Lamp Setup</title>

<style>
body {
  margin: 0;
  padding: 20px;
  font-family: Arial, sans-serif;
  background: #101827;
  color: white;
}

.container {
  max-width: 450px;
  margin: auto;
}

.card {
  background: #1e293b;
  padding: 20px;
  border-radius: 16px;
  margin-top: 15px;
}

h2 { margin-top: 0; }

button {
  width: 100%;
  padding: 13px;
  border: 0;
  border-radius: 9px;
  background: #2563eb;
  color: white;
  font-size: 16px;
  margin-top: 10px;
}

input {
  width: 100%;
  box-sizing: border-box;
  padding: 13px;
  margin-top: 10px;
  border-radius: 8px;
  border: 1px solid #475569;
  background: #0f172a;
  color: white;
}

.network {
  background: #334155;
  padding: 14px;
  border-radius: 9px;
  margin-top: 9px;
  cursor: pointer;
}

.network.selected {
  outline: 2px solid #22c55e;
}

small { color: #94a3b8; }

#message {
  margin-top: 12px;
  color: #86efac;
}
</style>
</head>

<body>
<div class="container">

<h2>Voice Lamp</h2>
<p>Wi-Fi Configuration Dashboard</p>

<div class="card">
  <h3>Connection Status</h3>
  <div id="status">Checking...</div>
</div>

<div class="card">
  <h3>Available Wi-Fi</h3>

  <button onclick="scanWiFi()">Scan Networks</button>

  <div id="networks">Press Scan Networks</div>
</div>

<div class="card">
  <h3>Connect to Wi-Fi</h3>

  <input id="ssid" placeholder="Wi-Fi Name">

  <input id="password" type="password"
         placeholder="Wi-Fi Password">

  <button onclick="connectWiFi()">Connect</button>

  <div id="message"></div>
</div>

<script>
let selectedSSID = "";

async function scanWiFi() {
  document.getElementById("networks").innerHTML =
    "Scanning...";

  try {
    const response = await fetch("/scan");
    const data = await response.json();

    let html = "";

    if (data.length === 0) {
      html = "No networks found";
    }

    data.forEach(network => {
      const safeSSID = network.ssid.replace(/'/g, "\\'");

      html += `
        <div class="network"
             onclick="selectNetwork('${safeSSID}', this)">
          <b>${network.ssid}</b><br>
          <small>
            Signal: ${network.rssi} dBm |
            ${network.security}
          </small>
        </div>
      `;
    });

    document.getElementById("networks").innerHTML = html;

  } catch(e) {
    document.getElementById("networks").innerHTML =
      "Scan failed";
  }
}

function selectNetwork(ssid, element) {
  selectedSSID = ssid;

  document.getElementById("ssid").value = ssid;

  document.querySelectorAll(".network")
    .forEach(x => x.classList.remove("selected"));

  element.classList.add("selected");
}

async function connectWiFi() {
  const ssid = document.getElementById("ssid").value;
  const password = document.getElementById("password").value;

  if (!ssid) {
    alert("Please select Wi-Fi");
    return;
  }

  document.getElementById("message").innerText =
    "Connecting...";

  const form = new URLSearchParams();
  form.append("ssid", ssid);
  form.append("password", password);

  try {
    const response = await fetch("/connect", {
      method: "POST",
      headers: {
        "Content-Type":
          "application/x-www-form-urlencoded"
      },
      body: form
    });

    const result = await response.json();

    document.getElementById("message").innerText =
      result.message;

    if (result.success) {
      setTimeout(updateStatus, 1000);
    }

  } catch(e) {
    document.getElementById("message").innerText =
      "Connection request failed";
  }
}

async function updateStatus() {
  try {
    const response = await fetch("/status");
    const data = await response.json();

    document.getElementById("status").innerText =
      data.connected
        ? "Connected: " + data.ssid + " (" + data.ip + ")"
        : "Not Connected";

  } catch(e) {
    document.getElementById("status").innerText =
      "Status unavailable";
  }
}

updateStatus();
</script>

</div>
</body>
</html>
)rawliteral";

// =================================================
// WIFI SCAN
// =================================================

void handleScan() {

  int count = WiFi.scanNetworks(false, true);

  JsonDocument doc;
  JsonArray array = doc.to<JsonArray>();

  for (int i = 0; i < count; i++) {

    JsonObject item = array.add<JsonObject>();

    item["ssid"] = WiFi.SSID(i);
    item["rssi"] = WiFi.RSSI(i);

    item["security"] =
      WiFi.encryptionType(i) == WIFI_AUTH_OPEN
        ? "Open"
        : "Secured";
  }

  String output;
  serializeJson(doc, output);

  server.send(200, "application/json", output);

  WiFi.scanDelete();
}

// =================================================
// WIFI STATUS
// =================================================

void handleStatus() {

  JsonDocument doc;

  bool connected =
    WiFi.status() == WL_CONNECTED;

  doc["connected"] = connected;
  doc["ssid"] = connected ? WiFi.SSID() : "";
  doc["ip"] = connected
    ? WiFi.localIP().toString()
    : "";

  String output;
  serializeJson(doc, output);

  server.send(200, "application/json", output);
}

// =================================================
// CONNECT WIFI
// =================================================

void handleConnect() {

  if (!server.hasArg("ssid") ||
      !server.hasArg("password")) {

    server.send(
      400,
      "application/json",
      "{\"success\":false,\"message\":\"Missing credentials\"}"
    );

    return;
  }

  String ssid = server.arg("ssid");
  String password = server.arg("password");

  ssid.trim();

  if (ssid.length() == 0) {
    server.send(
      400,
      "application/json",
      "{\"success\":false,\"message\":\"Invalid SSID\"}"
    );
    return;
  }

  Serial.println("Connecting to: " + ssid);

  WiFi.begin(ssid.c_str(), password.c_str());

  unsigned long start = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - start < WIFI_TIMEOUT) {

    delay(250);
  }

  if (WiFi.status() == WL_CONNECTED) {

    preferences.begin("voicelamp", false);

    preferences.putString("ssid", ssid);
    preferences.putString("password", password);

    preferences.end();

    savedSSID = ssid;
    wifiConnected = true;
    portalMode = false;

    server.send(
      200,
      "application/json",
      "{\"success\":true,\"message\":\"Wi-Fi connected and saved!\"}"
    );

    Serial.println("WiFi connected!");
    Serial.println(WiFi.localIP());

  } else {

    WiFi.disconnect();

    server.send(
      200,
      "application/json",
      "{\"success\":false,\"message\":\"Connection failed. Check password or signal.\"}"
    );
  }
}

/// =================================================
// START WIFI PORTAL
// =================================================

void startPortal() {

  portalMode = true;

  Serial.println("Starting WiFi Setup Portal");

  WiFi.mode(WIFI_AP_STA);

  WiFi.softAP(
    AP_SSID,
    AP_PASSWORD
  );

  Serial.print("AP IP: ");
  Serial.println(WiFi.softAPIP());

  server.on("/", HTTP_GET, []() {
    server.send_P(
      200,
      "text/html",
      DASHBOARD_HTML
    );
  });

  server.on("/scan", HTTP_GET, handleScan);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/connect", HTTP_POST, handleConnect);

  server.onNotFound([]() {
    server.sendHeader("Location", "http://192.168.4");
    server.send(302, "text/plain", "");
  });

  if (!serverStarted) {
    server.begin();
    serverStarted = true;
  }

  Serial.println("Dashboard: http://192.168.4.1");
}

// =================================================
// WIFI INITIALIZATION
// =================================================

void setupWiFi() {

  preferences.begin("voicelamp", true);

  String ssid = preferences.getString("ssid", "");
  String password = preferences.getString("password", "");

  preferences.end();

  savedSSID = ssid;

  if (ssid.length() == 0) {
    Serial.println("No saved WiFi");
    startPortal();
    return;
  }

  Serial.println("Connecting saved WiFi: " + ssid);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());

  unsigned long start = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - start < WIFI_TIMEOUT) {

    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {

    wifiConnected = true;

    Serial.println("\nWiFi connected");
    Serial.println(WiFi.localIP());

  } else {

    Serial.println("\nWiFi connection failed");

    WiFi.disconnect();
    startPortal();
  }
}

// =================================================
// AUDIO RECORD
// =================================================

bool recordAudio() {

  Serial.println("Recording...");

  size_t recorded = 0;

  while (recorded < AUDIO_SAMPLES) {

    size_t count = min(
      (size_t)BUFFER_SIZE,
      AUDIO_SAMPLES - recorded
    );

    size_t bytesRead = I2S.readBytes(
      (char*)samples,
      count * sizeof(int32_t)
    );

    size_t samplesRead =
      bytesRead / sizeof(int32_t);

    if (samplesRead == 0) continue;

    for (size_t i = 0; i < samplesRead; i++) {
      audioBuffer[recorded++] = processSample(samples[i]);
    }
  }

  Serial.println("Recording complete");

  return true;
}

// =================================================
// BASIC SPEECH / NOISE GATE
// =================================================

bool isLikelySpeech() {
  // 320 samples = 20 ms at 16 kHz
  const size_t FRAME_SIZE = 320;
  const float MIN_FRAME_RMS = max(100.0f, noiseFloor * 1.35f);

  double totalEnergy = 0.0;
  double frameRmsSum = 0.0;
  double frameRmsSqSum = 0.0;
  size_t frameCount = 0;
  size_t activeFrames = 0;
  size_t zeroCrossings = 0;

  for (size_t i = 0; i < AUDIO_SAMPLES; i++) {
    const float sample = (float)audioBuffer[i];
    totalEnergy += sample * sample;

    if (i > 0 &&
        ((audioBuffer[i] >= 0 && audioBuffer[i - 1] < 0) ||
         (audioBuffer[i] < 0 && audioBuffer[i - 1] >= 0))) {
      zeroCrossings++;
    }
  }

  const float overallRms = sqrt(totalEnergy / AUDIO_SAMPLES);
  const float zcr = (float)zeroCrossings / AUDIO_SAMPLES;

  for (size_t start = 0; start < AUDIO_SAMPLES; start += FRAME_SIZE) {
    const size_t end = min(start + FRAME_SIZE, AUDIO_SAMPLES);
    double frameEnergy = 0.0;

    for (size_t i = start; i < end; i++) {
      const double sample = audioBuffer[i];
      frameEnergy += sample * sample;
    }

    const float frameRms = sqrt(frameEnergy / (end - start));
    frameRmsSum += frameRms;
    frameRmsSqSum += frameRms * frameRms;
    frameCount++;

    if (frameRms >= MIN_FRAME_RMS) {
      activeFrames++;
    }
  }

  if (frameCount == 0) return false;

  const float meanFrameRms = frameRmsSum / frameCount;
  const float variance = max(0.0f,
    (float)(frameRmsSqSum / frameCount) - meanFrameRms * meanFrameRms);
  const float variation = meanFrameRms > 0.0f
    ? sqrt(variance) / meanFrameRms
    : 0.0f;
  const float activeRatio = (float)activeFrames / frameCount;

  Serial.printf(
    "Speech Gate | RMS: %.1f | ZCR: %.3f | Variation: %.2f | Active: %.2f | FrameMin: %.1f\n",
    overallRms, zcr, variation, activeRatio, MIN_FRAME_RMS
  );

  // Reject quiet or nearly constant background noise before using Gemini quota.
  if (overallRms < max(150.0f, noiseFloor * 1.25f)) return false;
  if (activeRatio < 0.12f) return false;
  if (variation < 0.18f) return false;
  if (zcr < 0.003f || zcr > 0.45f) return false;

  return true;
}

// =================================================
// WHISPER SPEECH TO TEXT (FastAPI + Faster-Whisper)
// =================================================

void sendToWhisperSTT() {

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("No internet WiFi");
    return;
  }

  if (String(WHISPER_API_URL).indexOf("YOUR-NGROK-URL") >= 0 ||
      String(WHISPER_API_KEY).length() == 0) {
    Serial.println("Please set Whisper API URL and API Key!");
    return;
  }

  // Build WAV + multipart/form-data in PSRAM.
  const size_t WAV_HEADER_SIZE = 44;
  const size_t WAV_BYTES = WAV_HEADER_SIZE + AUDIO_BYTES;
  const char* BOUNDARY = "----VoiceLampBoundary7MA4YWxkTrZu0gW";

  String partHeader = String("--") + BOUNDARY + "\r\n"
    "Content-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
    "Content-Type: audio/wav\r\n\r\n";
  String partTail = String("\r\n--") + BOUNDARY + "--\r\n";

  const size_t headerLen = partHeader.length();
  const size_t tailLen = partTail.length();
  const size_t bodyLen = headerLen + WAV_BYTES + tailLen;

  uint8_t* body = (uint8_t*)ps_malloc(bodyLen);
  if (!body) {
    Serial.println("PSRAM allocation failed for multipart body");
    return;
  }

  memcpy(body, partHeader.c_str(), headerLen);
  uint8_t* wavData = body + headerLen;

  auto writeLE16 = [](uint8_t* p, uint16_t value) {
    p[0] = value & 0xFF;
    p[1] = (value >> 8) & 0xFF;
  };
  auto writeLE32 = [](uint8_t* p, uint32_t value) {
    p[0] = value & 0xFF;
    p[1] = (value >> 8) & 0xFF;
    p[2] = (value >> 16) & 0xFF;
    p[3] = (value >> 24) & 0xFF;
  };

  memcpy(wavData, "RIFF", 4);
  writeLE32(wavData + 4, WAV_BYTES - 8);
  memcpy(wavData + 8, "WAVE", 4);
  memcpy(wavData + 12, "fmt ", 4);
  writeLE32(wavData + 16, 16);
  writeLE16(wavData + 20, 1);                 // PCM
  writeLE16(wavData + 22, 1);                 // Mono
  writeLE32(wavData + 24, SAMPLE_RATE);
  writeLE32(wavData + 28, SAMPLE_RATE * 2);
  writeLE16(wavData + 32, 2);
  writeLE16(wavData + 34, 16);
  memcpy(wavData + 36, "data", 4);
  writeLE32(wavData + 40, AUDIO_BYTES);
  memcpy(wavData + WAV_HEADER_SIZE, audioBuffer, AUDIO_BYTES);

  memcpy(body + headerLen + WAV_BYTES, partTail.c_str(), tailLen);

  WiFiClientSecure client;
  // Prototype setting. For production, validate the server certificate.
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(45000);

  if (!http.begin(client, WHISPER_API_URL)) {
    Serial.println("Whisper HTTPS initialization failed");
    free(body);
    return;
  }

  http.addHeader("Content-Type", String("multipart/form-data; boundary=") + BOUNDARY);
  http.addHeader("x-api-key", WHISPER_API_KEY);

  Serial.println("Sending WAV to Whisper FastAPI...");
  int httpCode = http.POST(body, bodyLen);
  free(body);

  if (httpCode > 0) {
    String response = http.getString();
    Serial.printf("Whisper HTTP Status: %d\n", httpCode);

    if (httpCode == 200) {
      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, response);

      if (!error) {
        String transcript = doc["text"] | "";
        transcript.trim();
        Serial.println("Recognized: " + transcript);

        if (transcript.indexOf("เปิดไฟ") >= 0) {
          setRelay(true);
        } else if (transcript.indexOf("ปิดไฟ") >= 0) {
          setRelay(false);
        } else if (transcript.length() == 0) {
          Serial.println("No speech recognized");
        } else {
          Serial.println("Unknown command");
        }
      } else {
        Serial.printf("Whisper JSON parsing failed: %s\n", error.c_str());
      }
    } else {
      Serial.println("Whisper API error response:");
      Serial.println(response);
    }
  } else {
    Serial.printf("Whisper connection error: %s\n",
                  http.errorToString(httpCode).c_str());
  }

  http.end();
}

// =================================================
// MICROPHONE LISTEN
// =================================================

void listenMicrophone() {

  size_t bytesRead = I2S.readBytes(
    (char*)samples,
    sizeof(samples)
  );

  int count = bytesRead / sizeof(int32_t);

  if (count == 0) return;

  double sum = 0;

  for (int i = 0; i < count; i++) {

    int16_t cleanSample = processSample(samples[i]);

    sum += (double)cleanSample * cleanSample;
  }

  float rms = sqrt(sum / count);

  float dynamicThreshold = max(MIN_THRESHOLD, noiseFloor * TRIGGER_MULTIPLIER);

  if (millis() - lastRmsPrint >= 300) {
    Serial.printf("Mic RMS: %.1f | NoiseFloor: %.1f | Threshold: %.1f\n", rms, noiseFloor, dynamicThreshold);
    lastRmsPrint = millis();
  }

  // ต้องพบเสียงดังเกิน Threshold ต่อเนื่องก่อน เพื่อลดการ Trigger จากเสียงกระแทกสั้น ๆ
  if (rms > dynamicThreshold) {
    if (triggerConfirmCount < TRIGGER_CONFIRM_BLOCKS) {
      triggerConfirmCount++;
    }
  } else {
    triggerConfirmCount = 0;
    noiseFloor = (noiseFloor * 0.96f) + (rms * 0.04f);
  }

  bool triggerReady = triggerConfirmCount >= TRIGGER_CONFIRM_BLOCKS;
  bool triggerCooldownReady = millis() - lastTrigger > COOLDOWN_MS;
  bool whisperCooldownReady = !whisperRequestSent ||
      millis() - lastWhisperRequest >= WHISPER_REQUEST_COOLDOWN_MS;

  if (triggerReady && triggerCooldownReady && whisperCooldownReady) {
    lastTrigger = millis();
    triggerConfirmCount = 0;

    Serial.printf("Sound detected: %.1f\n", rms);

    if (!recordAudio()) {
      Serial.println("Recording failed - Skip Whisper API");
      return;
    }

    // Noise is rejected locally. Only likely speech reaches Whisper FastAPI.
    if (!isLikelySpeech()) {
      Serial.println("Noise detected - Skip Whisper API");
      return;
    }

    lastWhisperRequest = millis();
    whisperRequestSent = true;
    Serial.println("Speech detected - Sending to Whisper");
    sendToWhisperSTT();
  } else if (triggerReady && !whisperCooldownReady) {
    // ไม่ส่งซ้ำระหว่างช่วง Cooldown ของ Whisper
    triggerConfirmCount = 0;
  }
}

// =================================================
// SETUP
// =================================================

void setup() {

  Serial.begin(115200);
  delay(1000);

  pinMode(RELAY_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);

  setRelay(false);

  Serial.println("\n=== VOICE LAMP ===");

  if (!psramFound()) {
    Serial.println("PSRAM not detected!");
    while (true) delay(1000);
  }

  audioBuffer =
    (int16_t*)ps_malloc(AUDIO_BYTES);

  if (!audioBuffer) {
    Serial.println("Audio allocation failed!");
    while (true) delay(1000);
  }

  setupWiFi();

  // OTA check at boot. If an update is installed, the device restarts.
  if (WiFi.status() == WL_CONNECTED) {
    otaCheckForUpdate(true);
  }

  I2S.setPins(
    I2S_BCLK,
    I2S_WS,
    -1,
    I2S_DIN,
    -1
  );

  if (!I2S.begin(
    I2S_MODE_STD,
    SAMPLE_RATE,
    I2S_DATA_BIT_WIDTH_32BIT,
    I2S_SLOT_MODE_MONO
  )) {

    Serial.println("I2S initialization failed!");

    while (true) delay(1000);
  }

  i2sReady = true;

  Serial.println("INMP441 Ready!");
  Serial.println("Voice Lamp Ready!");
}

// =================================================
// LOOP
// =================================================

void loop() {

  if (serverStarted) {
    server.handleClient();
  }

  // Periodic OTA check runs between microphone processing cycles.
  if (WiFi.status() == WL_CONNECTED) {
    otaCheckForUpdate(false);
  }

  if (WiFi.status() != WL_CONNECTED) {
    wifiConnected = false;

    if (!portalMode) {
      Serial.println("WiFi lost! Starting setup portal...");
      WiFi.disconnect();
      startPortal();
    }

    delay(2);
    return;
  }

  wifiConnected = true;

  if (i2sReady) {
    listenMicrophone();
  }
}

