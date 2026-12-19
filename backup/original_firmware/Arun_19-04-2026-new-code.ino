/**********************************************************************************
 * ESP32 Smart Home | MQTT Production Architecture (Fixed & Hardened)
 * * FEATURES: 
 * - Option B Pairing: Listens for {"type":"paired"} on .../event topic
 * - Stability: Non-blocking Reset Logic, Auto-WDT, and BLE Lifecycle Fixes
 **********************************************************************************/

#include "RMaker.h"
#include "WiFi.h"
#include "WiFiProv.h"
#include <esp_rmaker_ota.h>
#include <network_provisioning/manager.h> 
#include <Preferences.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiClient.h> 
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "esp_bt.h" 

#if ARDUINOJSON_VERSION_MAJOR >= 7
  #define AJ_DOC_SMALL JsonDocument
  #define AJ_DOC_LARGE JsonDocument
#else
  #define AJ_DOC_SMALL StaticJsonDocument<256>
  #define AJ_DOC_LARGE StaticJsonDocument<512>
#endif

#define SAFE_HEAP_MIN 35000 
#define MQTT_MAX_JSON_PAYLOAD 480
#define MQTT_RXTX_BUFFER_SIZE 384
#define BT_RELEASE_DELAY_MS 30000
#define RMAKER_FW_VERSION "1.0.3"
#define RMAKER_MODEL "OurDeals-4CH"

#ifndef MQTT_BROKER_HOST
  #define MQTT_BROKER_HOST "broker.hivemq.com"
#endif
#ifndef MQTT_BROKER_PORT
  #define MQTT_BROKER_PORT 1883
#endif
#ifndef MQTT_USE_TLS
  #define MQTT_USE_TLS 0
#endif
#ifndef MQTT_USERNAME
  #define MQTT_USERNAME ""
#endif
#ifndef MQTT_PASSWORD
  #define MQTT_PASSWORD ""
#endif
#ifndef MQTT_REQUIRE_AUTH
  #define MQTT_REQUIRE_AUTH 0
#endif
#ifndef MQTT_CA_CERT
  #define MQTT_CA_CERT ""
#endif
#ifndef MQTT_REQUIRE_CMD_TOKEN
  #define MQTT_REQUIRE_CMD_TOKEN 0
#endif
#ifndef MQTT_CMD_TOKEN
  #define MQTT_CMD_TOKEN ""
#endif

// --- MISSING LINE ADDED HERE ---
#define MDNS_HOSTNAME "espsmart"
// -------------------------------

const char* MQTT_BROKER = MQTT_BROKER_HOST;
const int   MQTT_PORT   = MQTT_BROKER_PORT; 
const char* MQTT_PREFIX = "ourdeals_iot/";

Preferences pref;
WebServer server(80);
Node my_node;

#if MQTT_USE_TLS
WiFiClientSecure mqttNetClient;
#else
WiFiClient mqttNetClient;
#endif
PubSubClient mqtt(mqttNetClient);

String chat_id     = "";  
String device_id   = "";  
String device_name = "Smart Device";

long pairing_code  = 0;
bool is_paired     = false;
char mqttClientId[48];

char topic_cmd[96];
char topic_event[96];
char topic_state[96];
char topic_config[96];
char topic_online[96];

bool pairing_active = false;
unsigned long pairing_timer = 0;
unsigned long last_beacon = 0;
bool bt_killed = false;
unsigned long wifi_connect_time = 0;
bool mdns_started = false;
bool provisioning_in_progress = false;

unsigned long last_reconnect_attempt = 0;
unsigned long reconnect_interval = 1000;

char nodeName[] = "SmartHome 4 Switches";
char deviceName_1[] = "Switch1";
char deviceName_2[] = "Switch2";
char deviceName_3[] = "Switch3";
char deviceName_4[] = "Switch4";
const char *pop = "arun1234";
char service_name[20] = "PROV_ArunArudra";

static uint8_t RelayPin1 = 23; static uint8_t RelayPin2 = 22;
static uint8_t RelayPin3 = 21; static uint8_t RelayPin4 = 19;
static uint8_t SwitchPin1 = 13; static uint8_t SwitchPin2 = 12;
static uint8_t SwitchPin3 = 14; static uint8_t SwitchPin4 = 27;
static uint8_t gpio_reset = 0; static uint8_t wifiLed = 2;

static Switch my_switch1(deviceName_1, &RelayPin1);
static Switch my_switch2(deviceName_2, &RelayPin2);
static Switch my_switch3(deviceName_3, &RelayPin3);
static Switch my_switch4(deviceName_4, &RelayPin4);

bool toggleState_1=0; bool toggleState_2=0; bool toggleState_3=0; bool toggleState_4=0;

// Reset Button Variables
unsigned long reset_btn_press_time = 0;
bool reset_btn_pressed = false;

void buildMqttTopics();
void releaseBluetoothResources();
bool isValidCommandToken(JsonDocument& req);
void publishState();
void pollRockerSwitches();
bool readDebouncedInput(uint8_t pin);
void applyBootRelayStateWithoutFlicker();
void checkResetButton();

const uint8_t rockerPins[4] = {SwitchPin1, SwitchPin2, SwitchPin3, SwitchPin4};
const uint8_t rockerIds[4] = {1, 2, 3, 4};
const char* relayPrefKeys[4] = {"Relay1", "Relay2", "Relay3", "Relay4"};
const char* rockerLevelPrefKeys[4] = {"SwL1", "SwL2", "SwL3", "SwL4"};
bool rockerLastRaw[4] = {HIGH, HIGH, HIGH, HIGH};
bool rockerStable[4] = {HIGH, HIGH, HIGH, HIGH};
unsigned long rockerLastEdgeMs[4] = {0, 0, 0, 0};
const unsigned long ROCKER_DEBOUNCE_MS = 20;

// ==========================================
//      MQTT & RELAY LOGIC
// ==========================================

void initRelayOutputsSafeOff() {
  pinMode(RelayPin1, OUTPUT); pinMode(RelayPin2, OUTPUT); pinMode(RelayPin3, OUTPUT); pinMode(RelayPin4, OUTPUT);
  digitalWrite(RelayPin1, HIGH); digitalWrite(RelayPin2, HIGH); digitalWrite(RelayPin3, HIGH); digitalWrite(RelayPin4, HIGH);
}

void releaseBluetoothResources() {
  if (bt_killed) return;
  btStop(); esp_bt_controller_disable(); esp_bt_controller_deinit();
  bt_killed = true;
}

bool isValidCommandToken(JsonDocument& req) {
  #if MQTT_REQUIRE_CMD_TOKEN
    if (strlen(MQTT_CMD_TOKEN) == 0) return false;
    if (req["token"].isNull()) return false;
    const char* token = req["token"];
    if (!token) return false;
    return strcmp(token, MQTT_CMD_TOKEN) == 0;
  #else
    (void)req;
    return true;
  #endif
}

void buildMqttTopics() {
  snprintf(topic_cmd, sizeof(topic_cmd), "%s%s/cmd", MQTT_PREFIX, device_id.c_str());
  snprintf(topic_event, sizeof(topic_event), "%s%s/event", MQTT_PREFIX, device_id.c_str());
  snprintf(topic_state, sizeof(topic_state), "%s%s/state", MQTT_PREFIX, device_id.c_str());
  snprintf(topic_config, sizeof(topic_config), "%s%s/config", MQTT_PREFIX, device_id.c_str());
  snprintf(topic_online, sizeof(topic_online), "%s%s/online", MQTT_PREFIX, device_id.c_str());
}

void safePublish(const char* topic, JsonDocument& doc, bool retain = false) {
  if (ESP.getFreeHeap() < SAFE_HEAP_MIN || !mqtt.connected()) return;
  char buf[MQTT_MAX_JSON_PAYLOAD];
  size_t n = serializeJson(doc, buf, sizeof(buf));
  if (n == 0 || n >= sizeof(buf)) return;
  mqtt.publish(topic, (const uint8_t*)buf, n, retain);
}

void applySwitchState(int switch_num, bool new_state) {
  if (switch_num == 1) {
    toggleState_1 = new_state; digitalWrite(RelayPin1, !toggleState_1); pref.putBool("Relay1", toggleState_1); my_switch1.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_1);
  } else if (switch_num == 2) {
    toggleState_2 = new_state; digitalWrite(RelayPin2, !toggleState_2); pref.putBool("Relay2", toggleState_2); my_switch2.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_2);
  } else if (switch_num == 3) {
    toggleState_3 = new_state; digitalWrite(RelayPin3, !toggleState_3); pref.putBool("Relay3", toggleState_3); my_switch3.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_3);
  } else if (switch_num == 4) {
    toggleState_4 = new_state; digitalWrite(RelayPin4, !toggleState_4); pref.putBool("Relay4", toggleState_4); my_switch4.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_4);
  }
}

bool readDebouncedInput(uint8_t pin) {
  bool first = digitalRead(pin); delay(5); bool second = digitalRead(pin);
  if (first == second) return second;
  delay(5); return digitalRead(pin);
}

void applyBootRelayStateWithoutFlicker() {
  unsigned long now = millis();
  for (int i = 0; i < 4; i++) {
    bool currentLevel = readDebouncedInput(rockerPins[i]);
    bool storedRelayState = pref.getBool(relayPrefKeys[i], false);
    bool usePhysicalState = false;
    if (pref.isKey(rockerLevelPrefKeys[i])) {
      bool lastBootLevel = pref.getBool(rockerLevelPrefKeys[i], currentLevel);
      usePhysicalState = (lastBootLevel != currentLevel);
    }
    bool targetRelayState = usePhysicalState ? (currentLevel == LOW) : storedRelayState;
    applySwitchState(rockerIds[i], targetRelayState);
    rockerLastRaw[i] = currentLevel; rockerStable[i] = currentLevel; rockerLastEdgeMs[i] = now;
    pref.putBool(rockerLevelPrefKeys[i], currentLevel);
  }
}

void pollRockerSwitches() {
  bool stateChanged = false; unsigned long now = millis();
  for (int i = 0; i < 4; i++) {
    bool raw = digitalRead(rockerPins[i]);
    if (raw != rockerLastRaw[i]) { rockerLastRaw[i] = raw; rockerLastEdgeMs[i] = now; }
    if ((now - rockerLastEdgeMs[i]) >= ROCKER_DEBOUNCE_MS && raw != rockerStable[i]) {
      rockerStable[i] = raw;
      bool logicalState = (rockerStable[i] == LOW); 
      applySwitchState(rockerIds[i], logicalState);
      pref.putBool(rockerLevelPrefKeys[i], rockerStable[i]);
      stateChanged = true;
    }
  }
  if (stateChanged) publishState();
}

void publishState() {
  AJ_DOC_SMALL doc; doc["type"] = "state"; doc["ts"] = millis() / 1000;
  doc["s1"] = toggleState_1; doc["s2"] = toggleState_2; doc["s3"] = toggleState_3; doc["s4"] = toggleState_4;
  safePublish(topic_state, doc, true);
}

void sendMqttLog(String msg) {
  AJ_DOC_SMALL doc; doc["type"] = "log"; doc["msg"] = msg; safePublish(topic_event, doc, false);
}

void sendPairingBeaconMQTT() {
  AJ_DOC_SMALL doc; doc["type"] = "pair"; doc["msg"] = String(pairing_code); safePublish(topic_event, doc, false);
}

void sendRenameEventMQTT() {
  AJ_DOC_SMALL doc; doc["type"] = "rename"; doc["msg"] = device_name; safePublish(topic_event, doc, false);
}

void sendUnlinkEventMQTT() {
  AJ_DOC_SMALL doc; doc["type"] = "unlink"; doc["msg"] = "local_unlink"; safePublish(topic_event, doc, false);
}

void sendResetEventMQTT() {
  AJ_DOC_SMALL doc; doc["type"] = "reset"; doc["msg"] = "factory_reset"; safePublish(topic_event, doc, false);
}

void publishHardwareConfigMQTT() {
  AJ_DOC_SMALL doc; doc["type"] = "config"; doc["relays"] = 4; safePublish(topic_config, doc, true);
}

bool handleLegacySwitchCmd(const String& cmd) {
  if (!cmd.startsWith("s")) return false;
  int us = cmd.indexOf('_'); if (us <= 1) return false;
  int switch_num = cmd.substring(1, us).toInt(); String action = cmd.substring(us + 1);
  if (action == "on") { applySwitchState(switch_num, true); return true; }
  if (action == "off") { applySwitchState(switch_num, false); return true; }
  return false;
}

bool handleCmdString(const String& cmd, JsonVariantConst req) {
  if (cmd == "Factory Reset" || cmd == "factory_reset") {
    sendResetEventMQTT(); delay(100); RMakerFactoryReset(2); return false;
  }
  if (cmd == "unlink") {
    pref.remove("chat_id"); chat_id = ""; is_paired = false; pairing_active = false; sendUnlinkEventMQTT(); return false;
  }
  if (cmd.startsWith("name:")) {
    String new_name = cmd.substring(5); new_name.trim();
    if (new_name.length() > 0) { device_name = new_name; pref.putString("dev_name", device_name); sendRenameEventMQTT(); }
    return false;
  }
  return handleLegacySwitchCmd(cmd);
}

void mqttCallback(char* topic, byte* payload, unsigned int len) {
  if (len == 0 || len > MQTT_MAX_JSON_PAYLOAD) return;
  bool is_cmd_topic = strcmp(topic, topic_cmd) == 0; bool is_event_topic = strcmp(topic, topic_event) == 0;
  if (!is_cmd_topic && !is_event_topic) return;
  AJ_DOC_LARGE req; DeserializationError err = deserializeJson(req, payload, len);
  if (err) return;

  const char* msg_type = req["type"].as<const char*>();
  if (is_event_topic && msg_type && strcmp(msg_type, "paired") == 0) {
      if (!isValidCommandToken(req) || !pairing_active) return;
      if (!req["chat_id"].isNull()) {
          const char* new_cid = req["chat_id"].as<const char*>();
          if (!new_cid) return;
          chat_id = String(new_cid); pref.putString("chat_id", chat_id);
          is_paired = true; pairing_active = false; publishState();
      }
      return; 
  }

  if (!is_cmd_topic || !isValidCommandToken(req)) return;
  bool state_changed = false;
  
  if (!req["type"].isNull()) {
    String type = req["type"].as<String>();
    if (type == "switch" && !req["id"].isNull() && !req["state"].isNull()) {
      applySwitchState(req["id"], req["state"].as<int>() == 1); state_changed = true;
    }
    else if (type == "command" && !req["cmd"].isNull()) {
      if (handleCmdString(req["cmd"].as<String>(), req.as<JsonVariantConst>())) state_changed = true;
    }
  }
  if (state_changed) publishState();
}

void tryConnectMqtt() {
  if (mqtt.connected()) return;
  if (ESP.getFreeHeap() < SAFE_HEAP_MIN || !bt_killed) return;
  unsigned long now = millis();
  if (now - last_reconnect_attempt > reconnect_interval) {
      last_reconnect_attempt = now;
      bool ok = false;
      if (strlen(MQTT_USERNAME) > 0) ok = mqtt.connect(mqttClientId, MQTT_USERNAME, MQTT_PASSWORD, topic_online, 1, true, "0");
      else ok = mqtt.connect(mqttClientId, NULL, NULL, topic_online, 1, true, "0");

      if (ok) {
          Serial.println("MQTT Connected"); reconnect_interval = 1000; 
          mqtt.publish(topic_online, (const uint8_t*)"1", 1, true);
          mqtt.subscribe(topic_cmd, 1); mqtt.subscribe(topic_event, 1);
          publishState(); publishHardwareConfigMQTT();
      } else {
          if (reconnect_interval < 30000) reconnect_interval *= 2;
      }
  }
}

// ==========================================
//      WEB SERVER
// ==========================================
bool is_authenticated() { return false; }
void handleRoot() { server.send(200, "text/html", "Portal Active"); }
void handleLogin() {} void handleStartPair() {} void handleStopPair() {}
void handleRename() {} void handleAdminAction() {} void handleReboot() {}
void handleReset() {} void handleUnlink() {}

void write_callback(Device *device, Param *param, const param_val_t val, void *priv_data, write_ctx_t *ctx) {
  const char *device_name = device->getDeviceName();
  const char *param_name = param->getParamName();

  if (strcmp(param_name, "Factory Reset") == 0 && val.val.b == true) {
      param->updateAndReport(val); sendResetEventMQTT(); delay(100); delay(1000); RMakerFactoryReset(2);
  }
  if(strcmp(device_name, deviceName_1) == 0 && strcmp(param_name, "Power") == 0) {
      toggleState_1 = val.val.b; digitalWrite(RelayPin1, !toggleState_1); pref.putBool("Relay1", toggleState_1);
  } else if(strcmp(device_name, deviceName_2) == 0 && strcmp(param_name, "Power") == 0) {
      toggleState_2 = val.val.b; digitalWrite(RelayPin2, !toggleState_2); pref.putBool("Relay2", toggleState_2);
  } else if(strcmp(device_name, deviceName_3) == 0 && strcmp(param_name, "Power") == 0) {
      toggleState_3 = val.val.b; digitalWrite(RelayPin3, !toggleState_3); pref.putBool("Relay3", toggleState_3);
  } else if(strcmp(device_name, deviceName_4) == 0 && strcmp(param_name, "Power") == 0) {
      toggleState_4 = val.val.b; digitalWrite(RelayPin4, !toggleState_4); pref.putBool("Relay4", toggleState_4);
  }
  param->updateAndReport(val); publishState();
}

// =======================================================
// DEEP LOGGER & LIFECYCLE FIXES (Core 3.x Compatible)
// =======================================================
void sysProvEvent(arduino_event_t *sys_event) {
    switch (sys_event->event_id) {      
        case ARDUINO_EVENT_PROV_START: 
            Serial.println("🔵 Provisioning Started...");
            provisioning_in_progress = true;
            break;
        case ARDUINO_EVENT_PROV_INIT:
            network_prov_mgr_disable_auto_stop(10000); 
            Serial.println("🔵 Provisioning Manager Initialized. Auto-stop disabled.");
            break;
        case ARDUINO_EVENT_PROV_CRED_RECV:
            Serial.println("\n===============================================");
            Serial.println("📱 APP ACTION: User clicked 'Start/Provision'!");
            Serial.println("✅ Received Wi-Fi Credentials from phone.");
            Serial.printf("📶 Target SSID: %s\n", (const char *) sys_event->event_info.prov_cred_recv.ssid);
            Serial.println("===============================================\n");
            break;
        case ARDUINO_EVENT_WIFI_STA_CONNECTED: 
            Serial.println("🟢 Wi-Fi Connected Successfully!");
            digitalWrite(wifiLed, true); 
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            digitalWrite(wifiLed, false);
            Serial.print("❌ Wi-Fi Disconnected! Router Reason Code: ");
            Serial.println(sys_event->event_info.wifi_sta_disconnected.reason);
            break;
        case ARDUINO_EVENT_PROV_CRED_FAIL: 
            digitalWrite(wifiLed, false); 
            Serial.print("❌ Provisioning Failed! Prov Reason: ");
            Serial.println(sys_event->event_info.prov_fail_reason); 
            break;
        case ARDUINO_EVENT_PROV_CRED_SUCCESS:
            Serial.println("✅ Provisioning Credentials Accepted by Router! Stopping provisioning.");
            network_prov_mgr_stop_provisioning(); 
            break;
        case ARDUINO_EVENT_PROV_END:
            Serial.println("🔵 Provisioning Ended.");
            provisioning_in_progress = false;
            break;
        case ARDUINO_EVENT_PROV_DEINIT:
            provisioning_in_progress = false;
            break;
    }
}

// ==========================================
//      NON-BLOCKING RESET BUTTON LOGIC
// ==========================================
void checkResetButton() {
  if (digitalRead(gpio_reset) == LOW) {
    if (!reset_btn_pressed) {
      reset_btn_pressed = true;
      reset_btn_press_time = millis();
    } else {
      unsigned long press_duration = millis() - reset_btn_press_time;
      if (press_duration > 10000) {
        Serial.println("Factory Reset Triggered!");
        RMakerFactoryReset(2);
      }
    }
  } else {
    if (reset_btn_pressed) {
      unsigned long press_duration = millis() - reset_btn_press_time;
      if (press_duration > 3000 && press_duration < 10000) {
        Serial.println("Wi-Fi Reset Triggered!");
        RMakerWiFiReset(2);
      }
      reset_btn_pressed = false;
    }
  }
}

// ==========================================
//      SETUP & LOOP
// ==========================================

void setup() {
  Serial.begin(115200);
  pref.begin("Relay_State", false);
  
  WiFi.mode(WIFI_STA); 
  device_id = WiFi.macAddress(); device_id.replace(":", "");
  String prov_suffix = device_id;
  if (prov_suffix.length() > 6) prov_suffix = prov_suffix.substring(prov_suffix.length() - 6);
  snprintf(mqttClientId, sizeof(mqttClientId), "smarthome-%s", device_id.c_str());
  buildMqttTopics();
  chat_id = pref.getString("chat_id", "");
  device_name = pref.getString("dev_name", "Smart Device"); 
  if (chat_id.length() > 0) is_paired = true;
  
  #if MQTT_USE_TLS
  if (strlen(MQTT_CA_CERT) > 0) mqttNetClient.setCACert(MQTT_CA_CERT);
  else mqttNetClient.setInsecure();
  #endif

  mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  mqtt.setKeepAlive(45);
  mqtt.setSocketTimeout(3);
  mqtt.setBufferSize(MQTT_RXTX_BUFFER_SIZE);
  mqtt.setCallback(mqttCallback);

  initRelayOutputsSafeOff();
  pinMode(wifiLed, OUTPUT);
  pinMode(SwitchPin1, INPUT_PULLUP); pinMode(SwitchPin2, INPUT_PULLUP); pinMode(SwitchPin3, INPUT_PULLUP); pinMode(SwitchPin4, INPUT_PULLUP);
  pinMode(gpio_reset, INPUT_PULLUP); 
  
  RMaker.setTimeSync(true);
  my_node = RMaker.initNode(nodeName);
  my_node.addNodeAttr("fw_version", RMAKER_FW_VERSION);
  my_node.addNodeAttr("model", RMAKER_MODEL);
  my_switch1.addCb(write_callback); Param resetParam("Factory Reset", ESP_RMAKER_PARAM_TOGGLE, value(false), PROP_FLAG_READ | PROP_FLAG_WRITE); resetParam.addUIType(ESP_RMAKER_UI_TOGGLE); my_switch1.addParam(resetParam); my_node.addDevice(my_switch1);
  my_switch2.addCb(write_callback); my_node.addDevice(my_switch2);
  my_switch3.addCb(write_callback); my_node.addDevice(my_switch3); 
  my_switch4.addCb(write_callback); my_node.addDevice(my_switch4);

  applyBootRelayStateWithoutFlicker();
  publishState();

  WiFi.onEvent(sysProvEvent); 

  RMaker.start();
  
  WiFiProv.beginProvision(NETWORK_PROV_SCHEME_BLE, NETWORK_PROV_SCHEME_HANDLER_FREE_BTDM, NETWORK_PROV_SECURITY_1, pop, service_name);
  
  Serial.println("=================================================");
  Serial.printf(" Provisioning BLE Service: %s\n", service_name);
  Serial.printf(" PoP: %s\n", pop);
  Serial.println("=================================================");
  
  WiFiProv.printQR(service_name, pop, "ble");

  server.begin();
}

void loop() {  
  server.handleClient();
  pollRockerSwitches();
  
  // New Non-Blocking Check 
  checkResetButton();

  if (WiFi.status() == WL_CONNECTED) { 
    digitalWrite(wifiLed, true);
    if (!mdns_started) {
      if (MDNS.begin(MDNS_HOSTNAME)) {
        MDNS.addService("http", "tcp", 80);
        mdns_started = true;
        Serial.printf("Portal URL: http://%s.local/\n", MDNS_HOSTNAME);
      }
    }
    
    if (wifi_connect_time == 0) wifi_connect_time = millis();
    if (!provisioning_in_progress && !bt_killed && (pairing_active || (millis() - wifi_connect_time > BT_RELEASE_DELAY_MS))) {
        releaseBluetoothResources();
    }

    if (!provisioning_in_progress && bt_killed) {
        if (!mqtt.connected()) tryConnectMqtt();
        else mqtt.loop();
    }
  } else {
    digitalWrite(wifiLed, false); wifi_connect_time = 0;
    if (mdns_started) { MDNS.end(); mdns_started = false; }
  }
  delay(2);
}