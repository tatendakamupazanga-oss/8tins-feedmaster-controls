#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <DHT.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_task_wdt.h>
#include <time.h>
#include <IRremoteESP8266.h>
#include <IRsend.h>

// ================= 1. FIREBASE CLOUD BRIDGE =================
const char* FIREBASE_HOST = "https://tins-feedmaster-default-rtdb.firebaseio.com";

// ================= 2. PIN DEFINITIONS =================
#define PIN_SENSOR_1     14   // D14: Sensor 1 (DHT22)
#define PIN_SENSOR_2     5    // D5:  Sensor 2 (DHT22)
#define PIN_GREY_SENSOR  13   // D13: Sensor 3 — Grey Sintered Probe (AM2301 / DHT21)

#define PIN_RELAY_CH4    19   // D19: Relay CH 4 (Spare)
#define PIN_RELAY_CH2    25   // D25: Relay CH 2 -> Contactor Coil (Humidifier / Mister)
#define PIN_IR_TX        18   // D18: IR Emitter (Change to 4 if wired to GPIO 4)

#define NEXTION_RX_PIN   26   // D26: Connected to Display TX
#define NEXTION_TX_PIN   27   // D27: Connected to Display RX

// Relay trigger levels (active HIGH)
#define RELAY_ON         HIGH
#define RELAY_OFF        LOW

// Nextion UI Colors (RGB565)
const uint16_t HMI_COLOR_OFF     = 6371;   // Dark slate (inactive)
const uint16_t HMI_COLOR_COOL_ON = 18104;  // Teal (active / COOL / AUTO)
const uint16_t HMI_COLOR_HEAT_ON = 64512;  // Warm orange (active HEAT / MANUAL)

// ================= CAPTURED 104-BIT ELECTRA_AC STATE ARRAYS =================
const uint16_t ELECTRA_STATE_LEN = kElectraAcStateLength; // 13 bytes (104 bits)

// Captured directly from your remote:
uint8_t STATE_HEAT_31[13] = {0xC3, 0xB8, 0xE0, 0x00, 0x20, 0x40, 0x80, 0x00, 0x00, 0x30, 0x00, 0x46, 0xB1};
uint8_t STATE_HEAT_32[13] = {0xC3, 0xC0, 0xE0, 0x00, 0x20, 0x40, 0x80, 0x00, 0x00, 0x30, 0x00, 0x46, 0xB9};

// Cool 17C -> 16C frames:
uint8_t STATE_COOL_17[13] = {0xC3, 0x4F, 0xE0, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x30, 0x00, 0x46, 0x08};
uint8_t STATE_COOL_16[13] = {0xC3, 0x47, 0xE0, 0x00, 0x20, 0x00, 0x80, 0x00, 0x00, 0x30, 0x00, 0x46, 0x00};

// Power OFF frame:
uint8_t STATE_AC_OFF[13]  = {0xC3, 0xB8, 0xE0, 0x00, 0x20, 0x40, 0x00, 0x00, 0x00, 0x30, 0x00, 0x46, 0x31};

// ================= 3. PRODUCTION TIMING & LOCKED AUTO WINDOWS =================
const unsigned long SENSOR_READ_INTERVAL_MS  = 2500;    // 2.5s: Local staggered sensor read
const unsigned long NEXTION_SYNC_INTERVAL_MS = 2000;    // 2.0s: Local HMI display refresh
const unsigned long MIN_ACTUATOR_DWELL_MS    = 12000;  // 15 s: Anti-short-cycle lock for AC in AUTO
const unsigned long AC_CMD_COOLDOWN_MS       = 4000;    // 4s: Prevents rapid double-taps on AC buttons

// LOCKED AUTO HUMIDIFIER CONSTANTS (Not editable by technician)
const unsigned long AUTO_HUMID_PULSE_MS      = 8000;    // 8 seconds ON splash in AUTO
const unsigned long AUTO_HUMID_SOAK_MS       = 150000;  // 2.5 minutes soak/check wait in AUTO

const unsigned long CMD_POLL_INTERVAL_MS     = 5000;    // 5s: Check dashboard remote commands
const unsigned long LIVE_CLOUD_HEARTBEAT_MS  = 30000;   // 30s: Max interval for live dashboard telemetry
const unsigned long HISTORY_LOG_INTERVAL_MS  = 600000;  // 10 min: Permanent CSV log snapshot (144/day)
const float EMERGENCY_MAX_TEMP               = 37.0;    // Bypasses 5-min lock if chamber overheats
unsigned long lastLocalModeChangeMs          = 0;
unsigned long lastManualAcCmdMs              = 0;

// ================= 4. ESP-NOW WIRELESS DIAGNOSTICS =================
uint8_t receiverMac[] = {0x24, 0x6F, 0x28, 0xAB, 0xCD, 0xEF};

typedef struct DiagnosticPacket {
  float greyTemp;
  float greyHum;
  float s1Temp;
  float s1Hum;
  float s2Temp;
  float avgTemp;
  float avgHum;
  bool wifiConnected;
  char ipStr[20];
} DiagnosticPacket;

DiagnosticPacket diagData;
bool espNowReady = false;

// ================= 5. SENSOR & SYSTEM OBJECTS =================
#define DHTTYPE_STD      DHT22
#define DHTTYPE_GREY     DHT21

DHT dht1(PIN_SENSOR_1, DHTTYPE_STD);
DHT dht2(PIN_SENSOR_2, DHTTYPE_STD);
DHT dhtGrey(PIN_GREY_SENSOR, DHTTYPE_GREY);
IRsend irsend(PIN_IR_TX);

HardwareSerial nextionSerial(2);
WebServer server(80);
WiFiManager wm;
Preferences prefs;

// ================= 6. SYSTEM & TECHNICIAN STATE =================
float roomTemp         = 29.4;
float roomHum          = 65.0;

// Individual sensor readings (-1.0 indicates FAULT / OFFLINE)
float s1Temp = -1.0, s1Hum = -1.0;
float s2Temp = -1.0, s2Hum = -1.0;
float s3Temp = -1.0, s3Hum = -1.0;
int   activeSensors    = 0;
int   validHumCount    = 0;
uint8_t sensorTurn     = 0;

float targetTemp       = 27.0;
float targetHum        = 65.0;

String operatingMode   = "AUTO"; // "AUTO" or "MANUAL"

// AUX AC State (IR)
bool   acPower         = false;
String acMode          = "HEAT"; // "HEAT" or "COOL"
int    acSetTemp       = 32;

// Humidifier State (Option A: Cyclic Timer in Manual + Latched Override)
bool   ch2HumidState       = false;
bool   humidManualLatch    = false; // true = latched ON continuously until pressed again
bool   manCycleIsPulsing   = false; // true = currently inside the ON splash of Manual cyclic timer
unsigned long manCycleNextMs = 0;   // Next phase transition timestamp for Manual cyclic timer

// Technician-Configurable Parameters (Stored in NVS Flash)
int    techManPulseSec     = 8;      // Default: 8s ON
int    techManOffMin       = 15;     // Default: 15m OFF (4 times/hour)
String techPin             = "0000"; // Default PIN: 0000 (used by web dashboard)
long   lastTechStamp       = 0;

// 2-Second Non-Blocking IR Follow-Up Sequence State
bool          irStep2Pending = false;
unsigned long irStep2DueMs   = 0;
uint8_t*      irStep2State   = nullptr;
int           irStep2Temp    = 32;

bool triggerWifiPortal = false;
long lastCommandStamp  = 0;

unsigned long lastSensorRead     = 0;
unsigned long lastNextionSync    = 0;
unsigned long lastActuatorSwitch = 0;
unsigned long acStateStartedAt   = 0;
unsigned long humidStartedAt     = 0;
unsigned long humidSoakUntil     = 0;
unsigned long lastCommandPoll    = 0;
unsigned long lastLiveSync       = 0;
unsigned long lastCloudLog       = 0;
bool forceLiveSync               = true;

String nextionRxBuffer           = "";
unsigned long lastHmiCmdMs       = 0;

// ================= LOGBOOK HELPER (/events.json) =================
String fmtRunDuration(unsigned long ms) {
  unsigned long sec = ms / 1000;
  return (sec >= 60) ? (String(sec / 60) + "m " + String(sec % 60) + "s") : (String(sec) + "s");
}

void logActivityEvent(String device, String action, String source, unsigned long durationSec = 0) {
  Serial.printf("[LOGBOOK] %s: %s (%s)\n", device.c_str(), action.c_str(), source.c_str());
  if (WiFi.status() != WL_CONNECTED) return;

  time_t now = time(nullptr);
  if (now < 1700000000) return;

  HTTPClient http;
  http.setTimeout(3000);
  http.begin(String(FIREBASE_HOST) + "/events.json");
  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<320> ev;
  ev["ts"]          = (unsigned long)now;
  ev["device"]      = device;
  ev["action"]      = action;
  ev["source"]      = source;
  ev["durationSec"] = durationSec;
  ev["roomTemp"]    = serialized(String(roomTemp, 1));
  ev["roomHum"]     = serialized(String(roomHum, 1));

  String payload;
  serializeJson(ev, payload);
  http.POST(payload);
  http.end();
}

// ================= NVS PERSISTENCE (SETPOINTS, MODE & TECH CONFIG) =================
void loadConfigFromFlash() {
  prefs.begin("8tins_tech", true);
  techManPulseSec = constrain(prefs.getInt("manOnSec", 8), 1, 120);
  techManOffMin   = constrain(prefs.getInt("manOffMin", 15), 1, 120);
  techPin         = prefs.getString("techPin", "0000");
  if (techPin.length() != 4) techPin = "0000";

  targetTemp      = constrain(prefs.getFloat("tgtTemp", 27.0), 24.0, 35.0);
  targetHum       = constrain(prefs.getFloat("tgtHum", 65.0), 50.0, 80.0);
  String savedM   = prefs.getString("opMode", "AUTO");
  operatingMode   = (savedM == "MANUAL") ? "MANUAL" : "AUTO";
  prefs.end();

  Serial.printf("[NVS] Restored -> Mode: %s | Target: %.1f C / %.0f%% | Manual Cycle: %ds ON / %dm OFF\n",
                operatingMode.c_str(), targetTemp, targetHum, techManPulseSec, techManOffMin);
}

void saveSetpointsToFlash() {
  prefs.begin("8tins_tech", false);
  prefs.putFloat("tgtTemp", targetTemp);
  prefs.putFloat("tgtHum", targetHum);
  prefs.putString("opMode", operatingMode);
  prefs.end();
}

void saveTechConfigToFlash() {
  prefs.begin("8tins_tech", false);
  prefs.putInt("manOnSec", techManPulseSec);
  prefs.putInt("manOffMin", techManOffMin);
  prefs.putString("techPin", techPin);
  prefs.end();
}

void syncTechConfigToFirebase() {
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  HTTPClient http;
  http.setTimeout(3000);
  http.begin(String(FIREBASE_HOST) + "/techConfig.json");
  http.addHeader("Content-Type", "application/json");

  time_t now = time(nullptr);
  long stamp = (now > 1700000000) ? (long)now : (lastTechStamp + 1);
  lastTechStamp = stamp;

  StaticJsonDocument<256> doc;
  doc["manPulseSec"] = techManPulseSec;
  doc["manOffMin"]   = techManOffMin;
  doc["techPin"]     = techPin;
  doc["updatedAt"]   = stamp;

  String payload;
  serializeJson(doc, payload);
  http.PUT(payload);
  http.end();
}

// ================= 104-BIT ELECTRA_AC IR TRANSMITTER (2-STEP SEQUENCE) =================
void sendElectraFrame(uint8_t* stateBytes, const char* label) {
  irsend.sendElectraAC(stateBytes, ELECTRA_STATE_LEN);
  Serial.printf("[IR TX] Sent ELECTRA_AC %s\n", label);
}

void processPendingIrStep() {
  if (irStep2Pending && (long)(millis() - irStep2DueMs) >= 0) {
    irStep2Pending = false;
    if (acPower && irStep2State != nullptr) {
      acSetTemp = irStep2Temp;
      sendElectraFrame(irStep2State, acMode == "COOL" ? "COOL STEP 2 (16C)" : "HEAT STEP 2 (32C)");
      forceLiveSync = true;
    }
  }
}

void applyAuxAcState(bool newPower, String newMode, int newTemp, String source) {
  if (newPower == acPower && newMode == acMode) return;

  if (source != "AUTO" && lastManualAcCmdMs > 0 && (millis() - lastManualAcCmdMs < AC_CMD_COOLDOWN_MS)) {
    unsigned long waitMs = AC_CMD_COOLDOWN_MS - (millis() - lastManualAcCmdMs);
    Serial.printf("[COOLDOWN] Ignoring rapid AC tap — wait %lu ms\n", waitMs);
    return;
  }
  if (source != "AUTO") {
    lastManualAcCmdMs = millis();
  }

  unsigned long prevRunSec = (acPower && acStateStartedAt > 0) ? ((millis() - acStateStartedAt) / 1000) : 0;

  if (newPower) {
    if (newMode == "COOL") {
      sendElectraFrame(STATE_COOL_17, "COOL STEP 1 (17C)");
      acSetTemp      = 17;
      irStep2State   = STATE_COOL_16;
      irStep2Temp    = 16;
      irStep2DueMs   = millis() + 2000;
      irStep2Pending = true;
    } else {
      newMode = "HEAT";
      sendElectraFrame(STATE_HEAT_31, "HEAT STEP 1 (31C)");
      acSetTemp      = 31;
      irStep2State   = STATE_HEAT_32;
      irStep2Temp    = 32;
      irStep2DueMs   = millis() + 2000;
      irStep2Pending = true;
    }
  } else {
    irStep2Pending = false;
    sendElectraFrame(STATE_AC_OFF, "POWER OFF");
  }

  if (!newPower) {
    String msg = "Switched OFF AC" + (prevRunSec > 0 ? " (Ran " + fmtRunDuration(prevRunSec * 1000) + ")" : "");
    logActivityEvent("AC", msg, source, prevRunSec);
    acStateStartedAt = 0;
  } else if (!acPower && newPower) {
    acStateStartedAt = millis();
    String seqLabel = (newMode == "COOL") ? "17C -> 16C" : "31C -> 32C";
    logActivityEvent("AC", "Switched ON " + newMode + " (" + seqLabel + ")", source, 0);
  } else if (newMode != acMode) {
    if (prevRunSec > 0) logActivityEvent("AC", "Ended " + acMode + " (" + fmtRunDuration(prevRunSec * 1000) + ")", source, prevRunSec);
    acStateStartedAt = millis();
    String seqLabel = (newMode == "COOL") ? "17C -> 16C" : "31C -> 32C";
    logActivityEvent("AC", "Switched AC to " + newMode + " (" + seqLabel + ")", source, 0);
  }

  acPower   = newPower;
  acMode    = newMode;
  lastActuatorSwitch = millis();
  forceLiveSync = true;
}

void setHumidifierState(bool newState, String source, String note = "") {
  if (newState == ch2HumidState) return;

  if (newState) {
    humidStartedAt = millis();
    ch2HumidState = true;
    digitalWrite(PIN_RELAY_CH2, RELAY_ON);
    logActivityEvent("HUMIDIFIER", "Switched ON Humidifier" + note, source, 0);
  } else {
    unsigned long ranMs = (humidStartedAt > 0) ? (millis() - humidStartedAt) : 0;
    ch2HumidState = false;
    humidStartedAt = 0;
    digitalWrite(PIN_RELAY_CH2, RELAY_OFF);
    String msg = "Switched OFF Humidifier" + (ranMs >= 1000 ? " (Ran " + fmtRunDuration(ranMs) + ")" : "") + note;
    logActivityEvent("HUMIDIFIER", msg, source, ranMs / 1000);
  }
  forceLiveSync = true;
}

// ================= MODE SWITCH & OPTION A HUMIDIFIER STATE MACHINE =================
void enterOperatingMode(String nextMode, String source) {
  if (nextMode == operatingMode) return;
  operatingMode = nextMode;
  lastLocalModeChangeMs = millis();
  saveSetpointsToFlash();

  if (operatingMode == "MANUAL") {
    // Entering MANUAL starts the 4x/hour cyclic timer immediately with an initial pulse
    humidManualLatch  = false;
    manCycleIsPulsing = true;
    manCycleNextMs    = millis() + ((unsigned long)techManPulseSec * 1000UL);
    setHumidifierState(true, source, " [Manual Cycle Start: " + String(techManPulseSec) + "s]");
  } else {
    // Returning to AUTO clears any Manual latch and resets soak timer for immediate AUTO check
    humidManualLatch  = false;
    manCycleIsPulsing = false;
    humidSoakUntil    = 0;
    setHumidifierState(false, source, " [Switched to AUTO]");
  }
  logActivityEvent("SYSTEM", "Switched Mode to " + operatingMode, source, 0);
}

void handleManualHumidifierToggle(String source) {
  if (!humidManualLatch) {
    // Latch continuously ON until pressed again
    humidManualLatch  = true;
    manCycleIsPulsing = false;
    setHumidifierState(true, source, " [Manual Latched ON]");
  } else {
    // Option A: Turn OFF and resume the cyclic wait interval
    humidManualLatch  = false;
    manCycleIsPulsing = false;
    manCycleNextMs    = millis() + ((unsigned long)techManOffMin * 60000UL);
    setHumidifierState(false, source, " [Unlatched -> Resuming " + String(techManOffMin) + "m Cycle]");
  }
}

void serviceHumidifierTimers() {
  if (operatingMode == "MANUAL") {
    if (humidManualLatch) {
      // Held ON continuously until operator toggles off
      if (!ch2HumidState) setHumidifierState(true, "MANUAL", " [Latched ON]");
      return;
    }

    // Cyclic timer in MANUAL mode (e.g., 8s ON / 15m OFF = 4 pulses/hour)
    if (manCycleIsPulsing) {
      if ((long)(millis() - manCycleNextMs) >= 0) {
        manCycleIsPulsing = false;
        manCycleNextMs    = millis() + ((unsigned long)techManOffMin * 60000UL);
        setHumidifierState(false, "MANUAL-CYCLE", " [Wait " + String(techManOffMin) + "m]");
      }
    } else {
      if ((long)(millis() - manCycleNextMs) >= 0) {
        manCycleIsPulsing = true;
        manCycleNextMs    = millis() + ((unsigned long)techManPulseSec * 1000UL);
        setHumidifierState(true, "MANUAL-CYCLE", " [Pulse " + String(techManPulseSec) + "s]");
      }
    }
  } else {
    // AUTO MODE (LOCKED: 8 seconds splash ON when >2% below target, then 10 minutes soak wait)
    if (ch2HumidState) {
      if (humidStartedAt > 0 && (millis() - humidStartedAt >= AUTO_HUMID_PULSE_MS)) {
        humidSoakUntil = millis() + AUTO_HUMID_SOAK_MS;
        setHumidifierState(false, "AUTO", " [8s Splash -> 10m Soak]");
      }
    } else if (validHumCount > 0 && millis() >= humidSoakUntil && roomHum < (targetHum - 2.0)) {
      setHumidifierState(true, "AUTO", " [8s Splash]");
    }
  }
}

// ================= ESP-NOW INITIALIZER =================
void initEspNowSender() {
  WiFi.mode(WIFI_STA);

  if (WiFi.status() == WL_CONNECTED) {
    int32_t channel = WiFi.channel();
    esp_wifi_set_promiscuous(true);
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
  }

  if (esp_now_init() != ESP_OK) {
    espNowReady = false;
    return;
  }

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, receiverMac, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;

  if (esp_now_is_peer_exist(receiverMac)) {
    esp_now_del_peer(receiverMac);
  }

  if (esp_now_add_peer(&peerInfo) == ESP_OK) {
    espNowReady = true;
  }
}

// ================= NEXTION SERIAL HELPERS =================
void sendNextionCmd(String cmd) {
  nextionSerial.print(cmd);
  nextionSerial.write(0xFF);
  nextionSerial.write(0xFF);
  nextionSerial.write(0xFF);
}

void syncNextionNetworkInfo() {
  if (WiFi.status() == WL_CONNECTED) {
    sendNextionCmd("t_v1.txt=\"CONNECTED\"");
    sendNextionCmd("t_v1.pco=11886");
    sendNextionCmd("t_v2.txt=\"" + WiFi.SSID() + "\"");
    sendNextionCmd("t_ip.txt=\"" + WiFi.localIP().toString() + "\"");
  } else {
    sendNextionCmd("t_v1.txt=\"OFFLINE / AP\"");
    sendNextionCmd("t_v1.pco=64512");
    sendNextionCmd("t_v2.txt=\"8Tins-Feedmaster-AP\"");
    sendNextionCmd("t_ip.txt=\"192.168.4.1\"");
  }
}

// Page 2 Adjustments: t_ton = Humidifier Ton (sec), t_toff = Hum Toff (min)
void syncNextionTechFields() {
  sendNextionCmd("t_ton.txt=\"" + String(techManPulseSec) + " sec\"");
  sendNextionCmd("t_toff.txt=\"" + String(techManOffMin) + " min\"");
}

// Page 1 Setpoints Sync (keeps HMI text boxes & global va0/va1 aligned with Dashboard)
void syncNextionSetpoints() {
  int tgtTempX10 = (int)round(targetTemp * 10.0);
  int tgtHumInt  = (int)round(targetHum);
  sendNextionCmd("page1.va0.val=" + String(tgtTempX10));
  sendNextionCmd("page1.va1.val=" + String(tgtHumInt));
  sendNextionCmd("t_tem_tgt.txt=\"" + String(targetTemp, 1) + " C\"");
  sendNextionCmd("t_hum_tgt.txt=\"" + String(tgtHumInt) + " % RH\"");
}

void updateNextionHMI() {
  // Page 0: Top Chamber Averages
  sendNextionCmd("t2.txt=\"" + String(roomTemp, 1) + " C\"");
  sendNextionCmd("t3.txt=\"" + String(roomHum, 1) + " %\"");

  // Page 0: Individual Sensor Temperatures
  sendNextionCmd(s1Temp > 0 ? "t_s1_t.txt=\"" + String(s1Temp, 1) + " C\"" : "t_s1_t.txt=\"FAULT\"");
  sendNextionCmd(s2Temp > 0 ? "t_s2_t.txt=\"" + String(s2Temp, 1) + " C\"" : "t_s2_t.txt=\"FAULT\"");
  sendNextionCmd(s3Temp > 0 ? "t_s3_t.txt=\"" + String(s3Temp, 1) + " C\"" : "t_s3_t.txt=\"FAULT\"");

  // Page 0: Individual Sensor Humidities
  sendNextionCmd(s1Hum > 0 ? "t_s1_h.txt=\"" + String(s1Hum, 1) + " %\"" : "t_s1_h.txt=\"FAULT\"");
  sendNextionCmd(s2Hum > 0 ? "t_s2_h.txt=\"" + String(s2Hum, 1) + " %\"" : "t_s2_h.txt=\"FAULT\"");
  sendNextionCmd(s3Hum > 0 ? "t_s3_h.txt=\"" + String(s3Hum, 1) + " %\"" : "t_s3_h.txt=\"FAULT\"");

  // Page 0: Bottom Actuator Status Banners
  sendNextionCmd(ch2HumidState ? "t4.txt=\"HUMIDIFIER: ON\"" : "t4.txt=\"HUMIDIFIER: OFF\"");
  sendNextionCmd((acPower && acMode == "HEAT") ? "t5.txt=\"AC HEAT: ON\"" : "t5.txt=\"AC HEAT: OFF\"");
  sendNextionCmd((acPower && acMode == "COOL") ? "t6.txt=\"AC COOL: ON\"" : "t6.txt=\"AC COOL: OFF\"");

  // Page 1: Climate Control Live Sync + Instant Repaint (ref)
  bool heatOn = (acPower && acMode == "HEAT");
  bool coolOn = (acPower && acMode == "COOL");

  sendNextionCmd("t17.bco=" + String(ch2HumidState ? HMI_COLOR_COOL_ON : HMI_COLOR_OFF));
  sendNextionCmd("t18.bco=" + String(acPower ? (acMode == "HEAT" ? HMI_COLOR_HEAT_ON : HMI_COLOR_COOL_ON) : HMI_COLOR_OFF));
  sendNextionCmd("t19.bco=" + String(heatOn ? HMI_COLOR_HEAT_ON : HMI_COLOR_OFF));
  sendNextionCmd("t14.bco=" + String(coolOn ? HMI_COLOR_COOL_ON : HMI_COLOR_OFF));

  sendNextionCmd("t19.txt=\"AC HEAT\"");
  sendNextionCmd("t14.txt=\"AC COOL\"");

  if (operatingMode == "AUTO") {
    sendNextionCmd("b3.txt=\"Mode : Auto\"");
    sendNextionCmd("b3.bco=" + String(HMI_COLOR_COOL_ON));
    sendNextionCmd(ch2HumidState ? "t17.txt=\"HUMID: 8s SPLASH\"" : "t17.txt=\"HUMIDIFIER: AUTO\"");
    sendNextionCmd(acPower ? ("t18.txt=\"AC ON (" + acMode + ")\"") : "t18.txt=\"AC ON/OFF (AUTO)\"");
  } else {
    sendNextionCmd("b3.txt=\"Mode : Manual\"");
    sendNextionCmd("b3.bco=" + String(HMI_COLOR_HEAT_ON));
    if (humidManualLatch) {
      sendNextionCmd("t17.txt=\"HUMID: LATCHED ON\"");
    } else if (ch2HumidState) {
      sendNextionCmd("t17.txt=\"HUMID: CYCLE ON\"");
    } else {
      sendNextionCmd("t17.txt=\"HUMID: CYCLE WAIT\"");
    }
    sendNextionCmd(acPower ? ("t18.txt=\"AC: ON (" + acMode + ")\"") : "t18.txt=\"AC: OFF\"");
  }

  sendNextionCmd("ref b3");
  sendNextionCmd("ref t17");
  sendNextionCmd("ref t18");
  sendNextionCmd("ref t19");
  sendNextionCmd("ref t14");

  // Page 1 (Setpoints), Page 2 (Adjustments) & Page 4 (Network) Sync
  syncNextionSetpoints();
  syncNextionNetworkInfo();
  syncNextionTechFields();
}

// ================= SYNC LOCAL HMI CHANGES TO FIREBASE /commands.json =================
void syncLocalStateToFirebaseCommands() {
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  HTTPClient http;
  http.setTimeout(3000);
  http.begin(String(FIREBASE_HOST) + "/commands.json");
  http.addHeader("Content-Type", "application/json");

  time_t now = time(nullptr);
  long stamp = (now > 1700000000) ? (long)now : (lastCommandStamp + 1);
  lastCommandStamp = stamp;

  StaticJsonDocument<384> doc;
  doc["operatingMode"]     = operatingMode;
  doc["targetTemperature"] = serialized(String(targetTemp, 1));
  doc["targetHumidity"]    = serialized(String(targetHum, 1));
  doc["acPower"]           = acPower;
  doc["acMode"]            = acMode;
  doc["acSetTemp"]         = acSetTemp;
  doc["humidifier"]        = humidManualLatch;
  doc["updatedAt"]         = stamp;

  String payload;
  serializeJson(doc, payload);
  http.PUT(payload);
  http.end();
}

// ================= COMMAND PARSER (NEXTION -> ESP32) =================
void handleNextionCommand(String cmd) {
  int startIdx = cmd.indexOf("<CMD:");
  int endIdx   = cmd.lastIndexOf('>');
  if (startIdx < 0 || endIdx <= startIdx) return;

  String body = cmd.substring(startIdx + 5, endIdx);
  body.trim();
  if (body.length() == 0) return;

  Serial.println("[HMI RX] <CMD:" + body + "> | Mode: " + operatingMode);

  if (body == "SYNC_HMI") {
    updateNextionHMI();
    return;
  }

  static String lastBody = "";
  if (body == lastBody && (millis() - lastHmiCmdMs < 250)) return;
  lastBody = body;
  lastHmiCmdMs = millis();

  bool stateChanged = false;

  // 1. Chamber Setpoints (from ENTER button on Page 1)
  if (body.startsWith("SET_TEMP=")) {
    int sep = body.indexOf(";SET_HUM=");
    if (sep > 0) {
      float parsedT = body.substring(9, sep).toFloat();
      float parsedH = body.substring(sep + 9).toFloat();
      if (parsedT > 100.0) parsedT /= 10.0;
      if (parsedT >= 24.0 && parsedT <= 35.0) targetTemp = parsedT;
      if (parsedH >= 50.0 && parsedH <= 80.0) targetHum  = parsedH;
    } else {
      float parsedT = body.substring(9).toFloat();
      if (parsedT > 100.0) parsedT /= 10.0;
      if (parsedT >= 24.0 && parsedT <= 35.0) targetTemp = parsedT;
    }
    acSetTemp = (acMode == "COOL") ? 16 : 32;
    saveSetpointsToFlash();
    logActivityEvent("SYSTEM", "Setpoints -> " + String(targetTemp, 1) + "C / " + String((int)round(targetHum)) + "%", "HMI", 0);
    stateChanged = true;
  }
  // 2. Operating Mode Toggle / Set
  else if (body == "SET_MODE=MANUAL" || body == "SET_MODE=AUTO") {
    if (millis() - lastLocalModeChangeMs < 800) return;
    String nextMode = body.substring(9);
    if (nextMode != operatingMode) {
      enterOperatingMode(nextMode, "HMI");
      stateChanged = true;
    }
  }
  else if (body == "TOGGLE_MODE") {
    if (millis() - lastLocalModeChangeMs < 800) return;
    String nextMode = (operatingMode == "AUTO") ? "MANUAL" : "AUTO";
    enterOperatingMode(nextMode, "HMI");
    stateChanged = true;
  }
  // 3. Manual Overrides (t17 = Humidifier Option A Latch, t18 = AC ON/OFF, t19 = AC HEAT, t14 = AC COOL)
  else if (body == "TOGGLE_HUMIDIFIER" || body == "TOGGLE_FAN") {
    if (operatingMode != "MANUAL") {
      Serial.println("[BLOCKED] Switch to MANUAL mode first to toggle Humidifier");
      return;
    }
    handleManualHumidifierToggle("HMI");
    stateChanged = true;
  }
  else if (body == "TOGGLE_AC_POWER" || body == "TOGGLE_HEATER") {
    if (operatingMode != "MANUAL") return;
    int driveTemp = (acMode == "COOL") ? 16 : 32;
    applyAuxAcState(!acPower, acMode, driveTemp, "HMI");
    stateChanged = true;
  }
  else if (body == "TOGGLE_AC_MODE" || body == "TOGGLE_COOLER") {
    if (operatingMode != "MANUAL") return;
    String nextMode = (acMode == "HEAT") ? "COOL" : "HEAT";
    int driveTemp   = (nextMode == "COOL") ? 16 : 32;
    applyAuxAcState(true, nextMode, driveTemp, "HMI");
    stateChanged = true;
  }
  else if (body == "SET_AC_MODE=HEAT" || body == "SET_AC_MODE=COOL") {
    if (operatingMode != "MANUAL") return;
    String nextM  = body.substring(12);
    int driveTemp = (nextM == "COOL") ? 16 : 32;
    applyAuxAcState(true, nextM, driveTemp, "HMI");
    stateChanged = true;
  }
  // 4. Page 2 Adjustments: Manual Humidifier Cyclic Timer (+/- Buttons)
  else if (body == "TECH_ON_PLUS") {
    techManPulseSec = constrain(techManPulseSec + 1, 1, 120);
    saveTechConfigToFlash();
    syncTechConfigToFirebase();
    syncNextionTechFields();
    return;
  }
  else if (body == "TECH_ON_MINUS") {
    techManPulseSec = constrain(techManPulseSec - 1, 1, 120);
    saveTechConfigToFlash();
    syncTechConfigToFirebase();
    syncNextionTechFields();
    return;
  }
  else if (body == "TECH_OFF_PLUS") {
    techManOffMin = constrain(techManOffMin + 1, 1, 120);
    saveTechConfigToFlash();
    syncTechConfigToFirebase();
    syncNextionTechFields();
    return;
  }
  else if (body == "TECH_OFF_MINUS") {
    techManOffMin = constrain(techManOffMin - 1, 1, 120);
    saveTechConfigToFlash();
    syncTechConfigToFirebase();
    syncNextionTechFields();
    return;
  }

  // 5. WiFiManager Hotspot & Reboot Commands
  if (body == "WIFI_SETUP" || body == "WIFI_ENTER_SETUP") {
    triggerWifiPortal = true;
  }
  else if (body == "SYSTEM_REBOOT") {
    Serial.println("[SYSTEM] Rebooting ESP32...");
    delay(300);
    ESP.restart();
  }

  if (stateChanged) {
    forceLiveSync = true;
    syncLocalStateToFirebaseCommands();
    pushLiveTelemetryToFirebase();
  }

  updateNextionHMI();
}

// ================= HELPER: 3-VALUE MEDIAN =================
float getMedian3(float a, float b, float c) {
  float arr[3] = {a, b, c};
  for (int i = 0; i < 2; i++) {
    for (int j = i + 1; j < 3; j++) {
      if (arr[j] < arr[i]) {
        float tmp = arr[i];
        arr[i] = arr[j];
        arr[j] = tmp;
      }
    }
  }
  return arr[1];
}

// ================= STAGGERED WATCHDOG-SAFE SENSOR & CLIMATE ENGINE =================
void updateClimateControl() {
  esp_task_wdt_reset();
  yield();

  if (sensorTurn == 0) {
    float rawT1 = dht1.readTemperature();
    float rawH1 = dht1.readHumidity();
    s1Temp = (!isnan(rawT1) && rawT1 > 5.0 && rawT1 < 60.0) ? rawT1 : -1.0;
    s1Hum  = (!isnan(rawH1) && rawH1 >= 10.0 && rawH1 <= 100.0 && !(s1Temp < 0 && rawH1 >= 99.5)) ? rawH1 : -1.0;
  } else if (sensorTurn == 1) {
    float rawT2 = dht2.readTemperature();
    float rawH2 = dht2.readHumidity();
    s2Temp = (!isnan(rawT2) && rawT2 > 5.0 && rawT2 < 60.0) ? rawT2 : -1.0;
    s2Hum  = (!isnan(rawH2) && rawH2 >= 10.0 && rawH2 <= 100.0 && !(s2Temp < 0 && rawH2 >= 99.5)) ? rawH2 : -1.0;
  } else {
    float rawT3 = dhtGrey.readTemperature();
    float rawH3 = dhtGrey.readHumidity();
    s3Temp = (!isnan(rawT3) && rawT3 > 5.0 && rawT3 < 60.0) ? rawT3 : -1.0;
    s3Hum  = (!isnan(rawH3) && rawH3 >= 10.0 && rawH3 <= 100.0 && !(s3Temp < 0 && rawH3 >= 99.5)) ? rawH3 : -1.0;
  }

  sensorTurn = (sensorTurn + 1) % 3;
  yield();

  // 1. Independent Temperature Outlier Check
  if (s1Temp > 0 && s2Temp > 0 && s3Temp > 0) {
    float medianT = getMedian3(s1Temp, s2Temp, s3Temp);
    if (abs(s1Temp - medianT) > 5.0) s1Temp = -1.0;
    if (abs(s2Temp - medianT) > 5.0) s2Temp = -1.0;
    if (abs(s3Temp - medianT) > 5.0) s3Temp = -1.0;
  }

  // 2. Independent Humidity Outlier Check
  if (s1Hum > 0 && s2Hum > 0 && s3Hum > 0) {
    float medianH = getMedian3(s1Hum, s2Hum, s3Hum);
    if (abs(s1Hum - medianH) > 20.0) s1Hum = -1.0;
    if (abs(s2Hum - medianH) > 20.0) s2Hum = -1.0;
    if (abs(s3Hum - medianH) > 20.0) s3Hum = -1.0;
  }

  // 3. Recalculate Chamber Averages Independently
  float sumT = 0.0, sumH = 0.0;
  int validTempCount = 0;
  validHumCount = 0;

  if (s1Temp > 0) { sumT += s1Temp; validTempCount++; }
  if (s2Temp > 0) { sumT += s2Temp; validTempCount++; }
  if (s3Temp > 0) { sumT += s3Temp; validTempCount++; }

  if (s1Hum > 0)  { sumH += s1Hum;  validHumCount++; }
  if (s2Hum > 0)  { sumH += s2Hum;  validHumCount++; }
  if (s3Hum > 0)  { sumH += s3Hum;  validHumCount++; }

  int onlineProbes = 0;
  if (s1Temp > 0 || s1Hum > 0) onlineProbes++;
  if (s2Temp > 0 || s2Hum > 0) onlineProbes++;
  if (s3Temp > 0 || s3Hum > 0) onlineProbes++;
  activeSensors = onlineProbes;

  if (validTempCount > 0) roomTemp = sumT / validTempCount;
  if (validHumCount > 0)  roomHum  = sumH / validHumCount;

  // Wireless ESP-NOW telemetry packet
  if (espNowReady) {
    diagData.greyTemp      = s3Temp;
    diagData.greyHum       = s3Hum;
    diagData.s1Temp        = s1Temp;
    diagData.s1Hum         = s1Hum;
    diagData.s2Temp        = s2Temp;
    diagData.avgTemp       = roomTemp;
    diagData.avgHum        = roomHum;
    diagData.wifiConnected = (WiFi.status() == WL_CONNECTED);

    if (diagData.wifiConnected) {
      WiFi.localIP().toString().toCharArray(diagData.ipStr, sizeof(diagData.ipStr));
    } else {
      strncpy(diagData.ipStr, "192.168.4.1 (AP)", sizeof(diagData.ipStr));
    }
    esp_now_send(receiverMac, (uint8_t *)&diagData, sizeof(diagData));
  }

  // Automatic AC Control Loop
  if (operatingMode == "AUTO" && validTempCount > 0) {
    bool desiredAcPower  = acPower;
    String desiredAcMode = acMode;
    int desiredAcTemp    = (acMode == "COOL") ? 16 : 32;

    if (roomTemp < (targetTemp - 0.5)) {
      desiredAcPower = true;
      desiredAcMode  = "HEAT";
      desiredAcTemp  = 32;
    } else if (roomTemp > (targetTemp + 0.5)) {
      desiredAcPower = true;
      desiredAcMode  = "COOL";
      desiredAcTemp  = 16;
    } else if (roomTemp >= (targetTemp - 0.2) && roomTemp <= (targetTemp + 0.2)) {
      desiredAcPower = false;
    }

    bool stateWantsChange = (desiredAcPower != acPower) || (desiredAcPower && desiredAcMode != acMode);
    bool dwellElapsed     = (millis() - lastActuatorSwitch >= MIN_ACTUATOR_DWELL_MS) || (lastActuatorSwitch == 0);
    bool emergencyHeat    = (roomTemp >= EMERGENCY_MAX_TEMP);

    if (stateWantsChange && (dwellElapsed || emergencyHeat)) {
      applyAuxAcState(desiredAcPower, desiredAcMode, desiredAcTemp, "AUTO");
    }
  }

  digitalWrite(PIN_RELAY_CH4, RELAY_OFF);
  digitalWrite(PIN_RELAY_CH2, ch2HumidState ? RELAY_ON : RELAY_OFF);
}

// ================= FIREBASE 1: POLL REMOTE COMMANDS & TECH CONFIG =================
void pollFirebaseCommands() {
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  HTTPClient http;
  http.setTimeout(3000);

  // 1. Poll /commands.json
  http.begin(String(FIREBASE_HOST) + "/commands.json");
  int cmdCode = http.GET();
  if (cmdCode == 200) {
    String cmdBody = http.getString();
    if (cmdBody != "null" && cmdBody.length() > 2) {
      StaticJsonDocument<512> cmdDoc;
      if (!deserializeJson(cmdDoc, cmdBody)) {
        long stamp = cmdDoc["updatedAt"] | 0L;
        if (stamp > lastCommandStamp) {
          lastCommandStamp = stamp;
          bool setpointsUpdated = false;

          if (cmdDoc.containsKey("targetTemperature")) {
            float t = cmdDoc["targetTemperature"];
            if (t >= 24.0 && t <= 35.0 && abs(t - targetTemp) > 0.05) {
              targetTemp = t;
              setpointsUpdated = true;
            }
          }
          if (cmdDoc.containsKey("targetHumidity")) {
            float h = cmdDoc["targetHumidity"];
            if (h >= 50.0 && h <= 80.0 && abs(h - targetHum) > 0.1) {
              targetHum = h;
              setpointsUpdated = true;
            }
          }
          if (setpointsUpdated) {
            saveSetpointsToFlash();
          }

          if (cmdDoc.containsKey("operatingMode") && (millis() - lastLocalModeChangeMs > 5000)) {
            String cloudMode = cmdDoc["operatingMode"].as<String>();
            if ((cloudMode == "AUTO" || cloudMode == "MANUAL") && cloudMode != operatingMode) {
              enterOperatingMode(cloudMode, "DASHBOARD");
            }
          }
          if (operatingMode == "MANUAL") {
            bool reqAcPower  = cmdDoc.containsKey("acPower") ? (bool)cmdDoc["acPower"] : acPower;
            String reqAcMode = cmdDoc["acMode"] ? cmdDoc["acMode"].as<String>() : acMode;
            int defaultDrive = (reqAcMode == "COOL") ? 16 : 32;
            applyAuxAcState(reqAcPower, reqAcMode, defaultDrive, "DASHBOARD");

            if (cmdDoc.containsKey("humidifier")) {
              bool reqLatch = (bool)cmdDoc["humidifier"];
              if (reqLatch != humidManualLatch) {
                handleManualHumidifierToggle("DASHBOARD");
              }
            }
          } else {
            acSetTemp = (acMode == "COOL") ? 16 : 32;
          }
          if (cmdDoc.containsKey("operatorNote")) {
            String note = cmdDoc["operatorNote"].as<String>();
            note.trim();
            if (note.length() > 0) logActivityEvent("NOTE", note, "OPERATOR", 0);
          }

          forceLiveSync = true;
          updateNextionHMI();
        }
      }
    }
  }
  http.end();

  // 2. Poll /techConfig.json (Technician Manual Timer & PIN updates from Dashboard)
  http.begin(String(FIREBASE_HOST) + "/techConfig.json");
  int techCode = http.GET();
  if (techCode == 200) {
    String techBody = http.getString();
    if (techBody != "null" && techBody.length() > 2) {
      StaticJsonDocument<256> techDoc;
      if (!deserializeJson(techDoc, techBody)) {
        long tStamp = techDoc["updatedAt"] | 0L;
        if (tStamp > lastTechStamp) {
          lastTechStamp = tStamp;
          int newOn  = constrain((int)(techDoc["manPulseSec"] | techManPulseSec), 1, 120);
          int newOff = constrain((int)(techDoc["manOffMin"]   | techManOffMin),   1, 120);
          String newPin = techDoc["techPin"] | techPin;
          newPin.trim();
          if (newPin.length() != 4) newPin = techPin;

          if (newOn != techManPulseSec || newOff != techManOffMin || newPin != techPin) {
            techManPulseSec = newOn;
            techManOffMin   = newOff;
            techPin         = newPin;
            saveTechConfigToFlash();
            syncNextionTechFields();
            logActivityEvent("TECH", "Synced Tech Config (" + String(techManPulseSec) + "s ON / " + String(techManOffMin) + "m OFF)", "DASHBOARD", 0);
          }
        }
      }
    }
  }
  http.end();
}

// ================= FIREBASE 2: PUSH LIVE TELEMETRY (/telemetry.json) =================
void pushLiveTelemetryToFirebase() {
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  HTTPClient http;
  http.setTimeout(3000);

  String telUrl = String(FIREBASE_HOST) + "/telemetry.json";
  http.begin(telUrl);
  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<768> doc;
  doc["roomTemperature"]   = serialized(String(roomTemp, 1));
  doc["relativeHumidity"]  = serialized(String(roomHum, 1));

  doc["s1Temp"]            = serialized(s1Temp > 0 ? String(s1Temp, 1) : String("-1"));
  doc["s1Hum"]             = serialized(s1Hum  > 0 ? String(s1Hum, 1)  : String("-1"));
  doc["s2Temp"]            = serialized(s2Temp > 0 ? String(s2Temp, 1) : String("-1"));
  doc["s2Hum"]             = serialized(s2Hum  > 0 ? String(s2Hum, 1)  : String("-1"));
  doc["greyTemp"]          = serialized(s3Temp > 0 ? String(s3Temp, 1) : String("-1"));
  doc["greyHum"]           = serialized(s3Hum  > 0 ? String(s3Hum, 1)  : String("-1"));
  doc["activeSensors"]     = activeSensors;

  doc["targetTemperature"] = serialized(String(targetTemp, 1));
  doc["targetHumidity"]    = serialized(String(targetHum, 1));
  doc["operatingMode"]     = operatingMode;
  doc["acPower"]           = acPower;
  doc["acMode"]            = acMode;
  doc["acSetTemp"]         = acSetTemp;
  doc["humidifierStatus"]  = ch2HumidState ? "RUNNING" : "OFF";
  doc["humidManualLatch"]  = humidManualLatch;
  doc["manPulseSec"]       = techManPulseSec;
  doc["manOffMin"]         = techManOffMin;
  doc["fanStatus"]         = ch2HumidState ? "RUNNING" : "OFF";
  doc["heaterStatus"]      = (acPower && acMode == "HEAT") ? "RUNNING" : "OFF";
  doc["coolerStatus"]      = (acPower && acMode == "COOL") ? "RUNNING" : "OFF";
  doc["wifiConnected"]     = true;
  doc["ipAddress"]         = WiFi.localIP().toString();
  doc["uptimeSec"]         = millis() / 1000;
  doc["rssi"]              = WiFi.RSSI();

  String payload;
  serializeJson(doc, payload);
  http.PUT(payload);
  http.end();
  esp_task_wdt_reset();
}

// ================= FIREBASE 3: ARCHIVE 10-MINUTE HISTORICAL LOG (/logs.json) =================
void pushHistoricalLogToFirebase(unsigned long unixTs) {
  if (WiFi.status() != WL_CONNECTED) return;

  esp_task_wdt_reset();
  HTTPClient http;
  http.setTimeout(3500);

  String logsUrl = String(FIREBASE_HOST) + "/logs.json";
  http.begin(logsUrl);
  http.addHeader("Content-Type", "application/json");

  StaticJsonDocument<420> logDoc;
  logDoc["ts"]      = unixTs;
  logDoc["tAvg"]    = serialized(String(roomTemp, 1));
  logDoc["hAvg"]    = serialized(String(roomHum, 1));
  logDoc["s1T"]     = serialized(s1Temp > 0 ? String(s1Temp, 1) : String("-1"));
  logDoc["s1H"]     = serialized(s1Hum  > 0 ? String(s1Hum, 1)  : String("-1"));
  logDoc["s2T"]     = serialized(s2Temp > 0 ? String(s2Temp, 1) : String("-1"));
  logDoc["s2H"]     = serialized(s2Hum  > 0 ? String(s2Hum, 1)  : String("-1"));
  logDoc["s3T"]     = serialized(s3Temp > 0 ? String(s3Temp, 1) : String("-1"));
  logDoc["s3H"]     = serialized(s3Hum  > 0 ? String(s3Hum, 1)  : String("-1"));
  logDoc["mode"]    = operatingMode;
  logDoc["acPower"] = acPower ? 1 : 0;
  logDoc["acMode"]  = acPower ? acMode : "OFF";
  logDoc["acTemp"]  = acSetTemp;
  logDoc["humid"]   = ch2HumidState ? 1 : 0;

  String payload;
  serializeJson(logDoc, payload);
  int httpCode = http.POST(payload);
  http.end();

  Serial.printf("[LOG] Archived 10-min record (ts=%lu) -> HTTP %d\n", unixTs, httpCode);
  esp_task_wdt_reset();
}

// ================= LOCAL REST API (/api/telemetry) =================
void handleTelemetryAPI() {
  StaticJsonDocument<512> doc;
  doc["roomTemperature"]   = serialized(String(roomTemp, 1));
  doc["relativeHumidity"]  = serialized(String(roomHum, 1));
  doc["s1Temp"]            = s1Temp;
  doc["s1Hum"]             = s1Hum;
  doc["s2Temp"]            = s2Temp;
  doc["s2Hum"]             = s2Hum;
  doc["greyTemp"]          = s3Temp;
  doc["greyHum"]           = s3Hum;
  doc["activeSensors"]     = activeSensors;
  doc["targetTemperature"] = serialized(String(targetTemp, 1));
  doc["targetHumidity"]    = serialized(String(targetHum, 1));
  doc["operatingMode"]     = operatingMode;
  doc["acPower"]           = acPower;
  doc["acMode"]            = acMode;
  doc["acSetTemp"]         = acSetTemp;
  doc["humidifierStatus"]  = ch2HumidState ? "RUNNING" : "OFF";
  doc["humidManualLatch"]  = humidManualLatch;
  doc["manPulseSec"]       = techManPulseSec;
  doc["manOffMin"]         = techManOffMin;
  doc["wifiConnected"]     = (WiFi.status() == WL_CONNECTED);
  doc["ipAddress"]         = WiFi.localIP().toString();

  String json;
  serializeJson(doc, json);
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
}

// ================= SETUP =================
void setup() {
  Serial.begin(115200);
  nextionSerial.begin(9600, SERIAL_8N1, NEXTION_RX_PIN, NEXTION_TX_PIN);
  pinMode(NEXTION_RX_PIN, INPUT_PULLUP);
  nextionSerial.setTimeout(25);

  pinMode(PIN_RELAY_CH4, OUTPUT);
  pinMode(PIN_RELAY_CH2, OUTPUT);

  digitalWrite(PIN_RELAY_CH4, RELAY_OFF);
  digitalWrite(PIN_RELAY_CH2, RELAY_OFF);

  loadConfigFromFlash();

  if (operatingMode == "MANUAL") {
    manCycleIsPulsing = true;
    manCycleNextMs    = millis() + ((unsigned long)techManPulseSec * 1000UL);
    setHumidifierState(true, "BOOT", " [Manual Cycle Start: " + String(techManPulseSec) + "s]");
  }

  irsend.begin();
  dht1.begin();
  dht2.begin();
  dhtGrey.begin();

  // Seed all 3 sensors once on boot
  updateClimateControl();
  delay(150);
  updateClimateControl();
  delay(150);
  updateClimateControl();

  wm.setConfigPortalTimeout(3000);
  if (!wm.autoConnect("8Tins-Feedmaster-AP", "12345678")) {
    Serial.println("[WIFI] Portal timed out, running offline.");
  } else {
    Serial.print("[WIFI] Connected! IP: ");
    Serial.println(WiFi.localIP());
    configTime(2 * 3600, 0, "pool.ntp.org", "time.nist.gov"); // Harare / CAT (UTC+2)
    syncLocalStateToFirebaseCommands();
    syncTechConfigToFirebase();
  }

  initEspNowSender();

  server.on("/api/telemetry", HTTP_GET, handleTelemetryAPI);
  server.begin();
  syncNextionNetworkInfo();
  updateNextionHMI();
}

// ================= LOOP =================
void loop() {
  server.handleClient();
  processPendingIrStep();
  serviceHumidifierTimers(); // Services 8s AUTO splash + Option A Manual 4x/hr cyclic timer
  yield();

  if (triggerWifiPortal) {
    triggerWifiPortal = false;
    sendNextionCmd("t_v1.txt=\"PORTAL OPEN\"");
    sendNextionCmd("t_ip.txt=\"192.168.4.1\"");
    wm.setConfigPortalTimeout(300);
    wm.startConfigPortal("8Tins-Feedmaster-AP", "12345678");
    if (WiFi.status() == WL_CONNECTED) {
      configTime(2 * 3600, 0, "pool.ntp.org", "time.nist.gov");
      syncLocalStateToFirebaseCommands();
      syncTechConfigToFirebase();
    }
    initEspNowSender();
    syncNextionNetworkInfo();
  }

  while (nextionSerial.available()) {
    char c = (char)nextionSerial.read();
    if (c == '<') {
      nextionRxBuffer = "<";
    } else if (nextionRxBuffer.length() > 0) {
      nextionRxBuffer += c;
      if (c == '>') {
        handleNextionCommand(nextionRxBuffer);
        nextionRxBuffer = "";
      } else if (nextionRxBuffer.length() > 64) {
        nextionRxBuffer = "";
      }
    }
  }

  // 1. Local sensor sampling + climate logic (every 2.5s)
  if (millis() - lastSensorRead >= SENSOR_READ_INTERVAL_MS) {
    lastSensorRead = millis();
    updateClimateControl();
  }

  // 2. Local Nextion HMI refresh (every 2s)
  if (millis() - lastNextionSync >= NEXTION_SYNC_INTERVAL_MS) {
    lastNextionSync = millis();
    updateNextionHMI();
  }

  // 3. Poll dashboard remote commands & tech config (every 5s)
  if (millis() - lastCommandPoll >= CMD_POLL_INTERVAL_MS) {
    lastCommandPoll = millis();
    pollFirebaseCommands();
  }

  // 4. Push live telemetry to Firebase (every 30s OR immediately on state change)
  if (forceLiveSync || (millis() - lastLiveSync >= LIVE_CLOUD_HEARTBEAT_MS)) {
    lastLiveSync  = millis();
    forceLiveSync = false;
    pushLiveTelemetryToFirebase();
  }

  // 5. Archive permanent historical record to /logs.json (every 10 minutes)
  if (millis() - lastCloudLog >= HISTORY_LOG_INTERVAL_MS) {
    time_t now = time(nullptr);
    if (now > 1700000000) {
      lastCloudLog = millis();
      pushHistoricalLogToFirebase((unsigned long)now);
    }
  }
}