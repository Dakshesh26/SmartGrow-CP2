#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "DHT.h"
#include "OneButton.h"
#include <WiFi.h>
#include <WiFiManager.h>
#include <Firebase_ESP_Client.h>
#include "addons/TokenHelper.h"
#include "addons/RTDBHelper.h"

// Firebase config
#define API_KEY "AIzaSyAVBmMr0c2KHmZaD4rbF2h9q-ZAAwo0Xto"
#define DATABASE_URL "https://smartgrow-capstone-default-rtdb.asia-southeast1.firebasedatabase.app/"

// WiFiManager hotspot credentials
#define AP_NAME "SmartGrow-Setup"
#define AP_PASS "smartgrow123"

// GPIO pin assignments
#define BTN_SCREEN 18
#define BTN_PUMP 19
#define RELAY_PIN 26
#define DHTPIN 4
#define DHTTYPE DHT22
#define SOIL_PIN 34
#define LDR_PIN 35

// Sensor calibration and watering safety limits
const int DRY_SOIL_VAL = 2420;               // Raw ADC in dry soil
const int WET_SOIL_VAL = 1040;               // Raw ADC in wet soil
const int MOISTURE_THRESHOLD = 35;           // Local offline watering threshold (%)
const int MIN_VALID_MOISTURE = 5;            // Ignore <=5% (probe disconnected / in air)
const int MAX_AUTO_MOISTURE = 60;            // Don't auto-water if soil is already wet
const unsigned long PUMP_PULSE_MS = 3000;    // 3s pump burst per cycle
const unsigned long COOLDOWN_MS = 1800000;   // 30 min cooldown for water to soak in

// OLED display setup (128x64 I2C)
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// Sensors and physical buttons
DHT dht(DHTPIN, DHTTYPE);
OneButton buttonScreen(BTN_SCREEN, true);
OneButton buttonPump(BTN_PUMP, true);

// Firebase client objects
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
bool signupOK = false;

// Runtime state and timers
bool screenState = true;
bool relayState = false;
unsigned long lastLiveUpdate = 0;
unsigned long lastLogUpdate = 0;
unsigned long lastAutoWaterTime = 0;
unsigned long lastFirebaseRetry = 0;
bool hasAutoWateredOnce = false;

const long liveInterval = 3000;    // Live dashboard update every 3s
const long logInterval = 600000;   // Historical log entry every 10 mins

int readSoilPercent(int* rawOut = nullptr) {
  int raw = analogRead(SOIL_PIN);
  if (rawOut != nullptr) *rawOut = raw;
  return constrain(map(raw, DRY_SOIL_VAL, WET_SOIL_VAL, 0, 100), 0, 100);
}

int readLightPercent() {
  int raw = analogRead(LDR_PIN);
  return constrain(map(raw, 4095, 0, 0, 100), 0, 100);
}

// Show hotspot login details on OLED when Wi-Fi config portal opens
void configModeCallback(WiFiManager *myWiFiManager) {
  Serial.println("Entered Wi-Fi Setup Mode");
  display.clearDisplay();
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("- WIFI SETUP MODE -");
  display.setCursor(0, 16);
  display.print("SSID: SmartGrow-Setup");
  display.setCursor(0, 30);
  display.print("Pass: smartgrow123");
  display.setCursor(0, 46);
  display.print("Open: 192.168.4.1");
  display.display();
}

// Connect and authenticate with Firebase RTDB
void initFirebase() {
  display.clearDisplay();
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(10, 10);
  display.print("Wi-Fi Connected!");
  display.setCursor(10, 25);
  display.print("Connecting Firebase");
  display.display();

  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;

  if (Firebase.signUp(&config, &auth, "", "")) {
    Serial.println("Firebase Auth OK");
    signupOK = true;
  } else {
    Serial.printf("Firebase Auth Error: %s\n", config.signer.signupError.message.c_str());
  }

  config.token_status_callback = tokenStatusCallback;
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
}

void setup() {
  Serial.begin(115200);

  pinMode(SOIL_PIN, INPUT);
  pinMode(LDR_PIN, INPUT);
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, HIGH); // Relay is active-LOW, so HIGH keeps pump off

  dht.begin();

  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("OLED failed to connect"));
    for (;;);
  }

  // Button actions: click toggles OLED, double-click shows Wi-Fi info, hold resets Wi-Fi
  buttonScreen.attachClick(toggleScreen);
  buttonScreen.attachDoubleClick(showNetworkStatus);
  buttonScreen.attachLongPressStart(resetWiFiPortal);
  buttonPump.attachClick(onPhysicalPumpButton);

  display.clearDisplay();
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(10, 10);
  display.print("Connecting Wi-Fi...");
  display.display();

  // Auto-connect to saved Wi-Fi or start setup portal; fall back to offline mode on timeout
  WiFi.mode(WIFI_STA);
  WiFiManager wm;
  wm.setAPCallback(configModeCallback);
  wm.setConnectTimeout(15);
  wm.setConfigPortalTimeout(120);

  bool connected = wm.autoConnect(AP_NAME, AP_PASS);

  if (connected) {
    Serial.println("\nConnected to Wi-Fi");
    initFirebase();
    display.clearDisplay();
    display.setCursor(10, 25);
    display.print("System Ready!");
    display.display();
    delay(2000);
  } else {
    Serial.println("\nWi-Fi timeout -> Booting in OFFLINE fallback mode");
    display.clearDisplay();
    display.setCursor(10, 15);
    display.print("OFFLINE MODE");
    display.setCursor(10, 32);
    display.print("Local fallback ON");
    display.display();
    delay(2500);
  }
}

void loop() {
  buttonScreen.tick();
  buttonPump.tick();

  // Retry Firebase init every 15s if Wi-Fi comes back after an offline boot
  if (WiFi.status() == WL_CONNECTED && !signupOK && (millis() - lastFirebaseRetry >= 15000)) {
    lastFirebaseRetry = millis();
    initFirebase();
  }

  if (millis() - lastLiveUpdate >= liveInterval) {
    updateSensorsAndScreen();
    checkIrrigation();
  }
}

// Long-press GPIO 18 to wipe saved Wi-Fi credentials and reopen setup portal
void resetWiFiPortal() {
  screenState = true;
  display.clearDisplay();
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(10, 15);
  display.print("Resetting Wi-Fi...");
  display.setCursor(10, 32);
  display.print("Opening Setup Mode");
  display.display();

  WiFiManager wm;
  wm.resetSettings();
  delay(1500);
  ESP.restart();
}

void toggleScreen() {
  screenState = !screenState;
  if (!screenState) {
    display.clearDisplay();
    display.display();
  } else {
    updateSensorsAndScreen();
  }
}

void showNetworkStatus() {
  screenState = true;
  display.clearDisplay();
  display.drawRoundRect(0, 0, 128, 64, 8, WHITE);
  display.setTextColor(WHITE);
  display.setTextSize(1);
  display.setCursor(20, 10);
  display.print("- NETWORK INFO -");

  if (WiFi.status() == WL_CONNECTED) {
    display.setCursor(10, 26);
    display.print("SSID: ");
    display.print(WiFi.SSID());
    display.setCursor(10, 38);
    display.print("IP: ");
    display.print(WiFi.localIP());
    display.setCursor(10, 50);
    display.print("Sig: ");
    display.print(WiFi.RSSI());
    display.print(" dBm");
  } else {
    display.setCursor(10, 35);
    display.print("WiFi: OFFLINE MODE");
  }
  display.display();
  delay(3000);
  updateSensorsAndScreen();
}

void onPhysicalPumpButton() {
  triggerWateringCycle("Physical Button");
}

// Run a fixed 3s pump pulse and log both start and stop states to Firebase
void triggerWateringCycle(const char* source) {
  Serial.print("Watering triggered by: ");
  Serial.println(source);

  float temp = dht.readTemperature();
  float hum = dht.readHumidity();
  int soilPercentage = readSoilPercent();
  int lightPercentage = readLightPercent();

  relayState = true;

  if (screenState) {
    display.clearDisplay();
    display.drawRoundRect(0, 0, 128, 64, 8, WHITE);
    display.setTextColor(WHITE);
    display.setTextSize(2);
    display.setCursor(40, 15);
    display.print("PUMP");
    display.setCursor(10, 35);
    display.print("ACTIVATED");
    display.display();
  }

  if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK) {
    FirebaseJson json;
    if (!isnan(temp)) json.set("Temperature", temp);
    if (!isnan(hum)) json.set("Humidity", hum);
    json.set("SoilMoisture", soilPercentage);
    json.set("LightLevel", lightPercentage);
    json.set("PumpActive", true);
    json.set("Timestamp/.sv", "timestamp");
    Firebase.RTDB.pushJSON(&fbdo, "SmartGrow/Plants/Plant_01/Logs", &json);
    Firebase.RTDB.setBool(&fbdo, "SmartGrow/Plants/Plant_01/PumpActive", true);
    lastLogUpdate = millis();
  }

  // Trigger active-LOW relay for 3 seconds
  digitalWrite(RELAY_PIN, LOW);
  delay(PUMP_PULSE_MS);
  digitalWrite(RELAY_PIN, HIGH);
  relayState = false;

  temp = dht.readTemperature();
  hum = dht.readHumidity();
  soilPercentage = readSoilPercent();
  lightPercentage = readLightPercent();

  if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK) {
    FirebaseJson json;
    if (!isnan(temp)) json.set("Temperature", temp);
    if (!isnan(hum)) json.set("Humidity", hum);
    json.set("SoilMoisture", soilPercentage);
    json.set("LightLevel", lightPercentage);
    json.set("PumpActive", false);
    json.set("Timestamp/.sv", "timestamp");
    Firebase.RTDB.pushJSON(&fbdo, "SmartGrow/Plants/Plant_01/Logs", &json);
    Firebase.RTDB.setBool(&fbdo, "SmartGrow/Plants/Plant_01/PumpActive", false);
    lastLogUpdate = millis();
  }

  updateSensorsAndScreen();
}

// Check remote manual button, ML forecast alert, or offline fallback
void checkIrrigation() {
  unsigned long now = millis();
  int soilPercentage = readSoilPercent();
  bool cooldownReady = !hasAutoWateredOnce || (now - lastAutoWaterTime >= COOLDOWN_MS);

  if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK) {
    // 1. Remote "Water Now" button from web dashboard
    if (Firebase.RTDB.getBool(&fbdo, "SmartGrow/Plants/Plant_01/Control/ManualPumpTrigger")) {
      if (fbdo.boolData() == true) {
        triggerWateringCycle("Web Dashboard Button");
        Firebase.RTDB.setBool(&fbdo, "SmartGrow/Plants/Plant_01/Control/ManualPumpTrigger", false);
        Firebase.RTDB.setTimestamp(&fbdo, "SmartGrow/Plants/Plant_01/Control/LastCompletedAt");
        lastAutoWaterTime = millis();
        hasAutoWateredOnce = true;
        return;
      }
    }

    // 2. Auto-watering from ML 6h forecast (only run within 5%-60% moisture safety window)
    if (cooldownReady && soilPercentage > MIN_VALID_MOISTURE && soilPercentage < MAX_AUTO_MOISTURE) {
      if (Firebase.RTDB.getBool(&fbdo, "SmartGrow/Plants/Plant_01/Prediction/WateringAlert")) {
        if (fbdo.boolData() == true) {
          triggerWateringCycle("ML 6h Forecast Alert");
          // Reset alert flag so stale alerts won't keep watering if predict_worker stops
          Firebase.RTDB.setBool(&fbdo, "SmartGrow/Plants/Plant_01/Prediction/WateringAlert", false);
          lastAutoWaterTime = millis();
          hasAutoWateredOnce = true;
        }
      }
    }
  } else {
    // 3. Offline local fallback if Wi-Fi/Firebase is down
    if (cooldownReady && soilPercentage > MIN_VALID_MOISTURE && soilPercentage <= MOISTURE_THRESHOLD) {
      triggerWateringCycle("Offline Local Threshold Fallback");
      lastAutoWaterTime = millis();
      hasAutoWateredOnce = true;
    }
  }
}

// Read sensors, push live data + 10-min logs to Firebase, and refresh OLED
void updateSensorsAndScreen() {
  lastLiveUpdate = millis();

  float temp = dht.readTemperature();
  float hum = dht.readHumidity();

  int rawSoilValue = 0;
  int soilPercentage = readSoilPercent(&rawSoilValue);
  int lightPercentage = readLightPercent();

  Serial.printf("Raw Soil: %d | Soil: %d%% | Temp: %.1fC | Hum: %.1f%% | Light: %d%%\n",
                rawSoilValue, soilPercentage, temp, hum, lightPercentage);

  // Update live dashboard fields
  if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK) {
    FirebaseJson liveJson;
    if (!isnan(temp)) liveJson.set("Temperature", temp);
    if (!isnan(hum)) liveJson.set("Humidity", hum);
    liveJson.set("SoilMoisture", soilPercentage);
    liveJson.set("LightLevel", lightPercentage);
    liveJson.set("PumpActive", relayState);
    Firebase.RTDB.updateNode(&fbdo, "SmartGrow/Plants/Plant_01", &liveJson);
  }

  // Push historical log every 10 minutes
  if (millis() - lastLogUpdate >= logInterval) {
    lastLogUpdate = millis();

    if (WiFi.status() == WL_CONNECTED && Firebase.ready() && signupOK) {
      FirebaseJson logJson;
      if (!isnan(temp)) logJson.set("Temperature", temp);
      if (!isnan(hum)) logJson.set("Humidity", hum);
      logJson.set("SoilMoisture", soilPercentage);
      logJson.set("LightLevel", lightPercentage);
      logJson.set("PumpActive", relayState);
      logJson.set("Timestamp/.sv", "timestamp");
      Firebase.RTDB.pushJSON(&fbdo, "SmartGrow/Plants/Plant_01/Logs", &logJson);
    }
  }

  // Refresh OLED display
  if (screenState) {
    display.clearDisplay();
    display.setTextSize(1);
    display.setCursor(0, 0);
    if (WiFi.status() == WL_CONNECTED) {
      display.print("- SENSORS & RELAY -");
    } else {
      display.print("- OFFLINE FALLBACK -");
    }

    display.setCursor(0, 16); display.print("Temp: ");
    if (isnan(temp)) display.print("Err"); else { display.print(temp); display.print(" C"); }

    display.setCursor(0, 28); display.print("Hum : ");
    if (isnan(hum)) display.print("Err"); else { display.print(hum); display.print(" %"); }

    display.setCursor(0, 40); display.print("Soil: ");
    display.print(soilPercentage); display.print(" %");

    display.setCursor(0, 52); display.print("Lght: ");
    display.print(lightPercentage); display.print(" %");

    display.setCursor(64, 52); display.print("Pump: ");
    if (relayState) display.print("ON"); else display.print("OFF");

    display.display();
  }
}