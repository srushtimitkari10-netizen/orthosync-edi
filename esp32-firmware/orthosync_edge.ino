#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// --- Wi-Fi Credentials (Update for Ward/Home Wi-Fi mode) ---
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// --- ADC1 Sensor Pins (Wi-Fi Safe) ---
const int PIN_WRIST_UP    = 32;
const int PIN_WRIST_DOWN  = 33;
const int PIN_KNUCKLE_1   = 34;
const int PIN_KNUCKLE_2   = 35;
const int PIN_PALM_FSR    = 36;
const int PIN_KNUCKLE_FSR = 39;

// --- Haptic Motor Pin ---
const int PIN_HAPTIC_PWM  = 25;

// --- BLE UUIDs (Matches Web App Bluetooth Pairing) ---
#define SERVICE_UUID        "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define CHARACTERISTIC_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a8"

WebServer server(80);
BLECharacteristic* pCharacteristic = nullptr;
bool bleClientConnected = false;

// --- Surgeon Safety Thresholds ---
float maxWristUp     = 30.0;
float maxWristDown   = 30.0;
float maxKnuckle1    = 45.0;
float maxKnuckle2    = 45.0;
float maxPalmForce   = 15.0;
float maxKnuckleForce= 12.0;

// --- Calibration & EMA Filter State ---
float baseRaw[6] = {0};
float filtVal[6] = {0};
const float ALPHA = 0.25;
unsigned long hapticOffTime = 0;

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) { bleClientConnected = true; }
  void onDisconnect(BLEServer* pServer) { bleClientConnected = false; pServer->startAdvertising(); }
};

class CharCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pChar) {
    String rx = String(pChar->getValue().c_str());
    if (rx.startsWith("SET_CONFIG:")) {
      applyJsonConfig(rx.substring(11));
    }
  }
};

void applyJsonConfig(const String& jsonStr) {
  StaticJsonDocument<256> doc;
  if (!deserializeJson(doc, jsonStr)) {
    maxWristUp      = doc["max_wrist_up"]      | maxWristUp;
    maxWristDown    = doc["max_wrist_down"]    | maxWristDown;
    maxKnuckle1     = doc["max_knuckle_1"]     | maxKnuckle1;
    maxKnuckle2     = doc["max_knuckle_2"]     | maxKnuckle2;
    maxPalmForce    = doc["max_palm_force"]    | maxPalmForce;
    maxKnuckleForce = doc["max_knuckle_force"] | maxKnuckleForce;

    File f = LittleFS.open("/config.json", "w");
    if (f) { f.print(jsonStr); f.close(); }
  }
}

void triggerHapticGuard() {
  digitalWrite(PIN_HAPTIC_PWM, HIGH);
  hapticOffTime = millis() + 250;
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_HAPTIC_PWM, OUTPUT);
  digitalWrite(PIN_HAPTIC_PWM, LOW);
  LittleFS.begin(true);

  // Load saved limits if present
  if (LittleFS.exists("/config.json")) {
    File f = LittleFS.open("/config.json", "r");
    if (f) { applyJsonConfig(f.readString()); f.close(); }
  }

  // 2.5s Startup Auto-Calibration (50 samples @ 50ms)
  int pins[6] = {PIN_WRIST_UP, PIN_WRIST_DOWN, PIN_KNUCKLE_1, PIN_KNUCKLE_2, PIN_PALM_FSR, PIN_KNUCKLE_FSR};
  for (int s = 0; s < 50; s++) {
    for (int i = 0; i < 6; i++) baseRaw[i] += analogRead(pins[i]);
    delay(50);
  }
  for (int i = 0; i < 6; i++) baseRaw[i] /= 50.0;

  // Start Bluetooth BLE
  BLEDevice::init("ORTHOSYNC-ESP32");
  BLEServer* pServer = BLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());
  BLEService* pService = pServer->createService(SERVICE_UUID);
  pCharacteristic = pService->createCharacteristic(
    CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_NOTIFY
  );
  pCharacteristic->addDescriptor(new BLE2902());
  pCharacteristic->setCallbacks(new CharCallbacks());
  pService->start();
  pServer->getAdvertising()->start();

  // Start Wi-Fi (Non-blocking)
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 4000) delay(200);

  if (WiFi.status() == WL_CONNECTED) {
    server.enableCORS(true);
    server.on("/sensors", HTTP_GET, []() {
      String json = "{\"wristUp\":" + String(filtVal[0], 1) +
                    ",\"wristDown\":" + String(filtVal[1], 1) +
                    ",\"knuckle1\":" + String(filtVal[2], 1) +
                    ",\"knuckle2\":" + String(filtVal[3], 1) +
                    ",\"palmForce\":" + String(filtVal[4], 1) +
                    ",\"knuckleForce\":" + String(filtVal[5], 1) + "}";
      server.send(200, "application/json", json);
    });
    server.on("/config", HTTP_POST, []() {
      if (server.hasArg("plain")) applyJsonConfig(server.arg("plain"));
      server.send(200, "application/json", "{\"status\":\"UPDATED\"}");
    });
    server.begin();
    Serial.print("WIFI_IP:");
    Serial.println(WiFi.localIP());
  }
}

void loop() {
  int pins[6] = {PIN_WRIST_UP, PIN_WRIST_DOWN, PIN_KNUCKLE_1, PIN_KNUCKLE_2, PIN_PALM_FSR, PIN_KNUCKLE_FSR};
  float scales[6] = {0.06, 0.06, 0.08, 0.08, 0.015, 0.015}; // Maps ADC delta to degrees / Newtons

  for (int i = 0; i < 6; i++) {
    float delta = max(0.0f, (float)analogRead(pins[i]) - baseRaw[i]);
    float mapped = delta * scales[i];
    filtVal[i] = ALPHA * mapped + (1.0 - ALPHA) * filtVal[i];
  }

  // Real-Time Haptic Safety Interlock
  if (filtVal[0] > maxWristUp || filtVal[1] > maxWristDown ||
      filtVal[2] > maxKnuckle1 || filtVal[3] > maxKnuckle2 ||
      filtVal[4] > maxPalmForce || filtVal[5] > maxKnuckleForce) {
    triggerHapticGuard();
  }
  if (hapticOffTime > 0 && millis() > hapticOffTime) {
    digitalWrite(PIN_HAPTIC_PWM, LOW);
    hapticOffTime = 0;
  }

  // Format Telemetry Line
  char line[96];
  snprintf(line, sizeof(line), "LIVE:%.1f,%.1f,%.1f,%.1f,%.1f,%.1f",
           filtVal[0], filtVal[1], filtVal[2], filtVal[3], filtVal[4], filtVal[5]);

  // 1. Stream over USB Serial
  Serial.println(line);

  // 2. Stream over Bluetooth BLE if paired
  if (bleClientConnected && pCharacteristic != nullptr) {
    pCharacteristic->setValue(line);
    pCharacteristic->notify();
  }

  // 3. Handle incoming USB Serial commands from Web App
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd.startsWith("SET_CONFIG:")) applyJsonConfig(cmd.substring(11));
  }

  // 4. Handle incoming Wi-Fi HTTP requests
  if (WiFi.status() == WL_CONNECTED) server.handleClient();

  delay(20); // 50 Hz sampling loop
}