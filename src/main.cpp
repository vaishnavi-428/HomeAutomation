/* ESP32 RainMaker four-channel relay firmware. */

#include "RMaker.h"
#include "WiFi.h"
#include "WiFiProv.h"
#include <Preferences.h>
#include <cJSON.h>
#include <ctype.h>
#include <esp_random.h>
#include <esp_rmaker_cmd_resp.h>
#include <esp_rmaker_ota.h>
#include <esp_wifi.h>
#include <network_provisioning/manager.h>
#include <network_provisioning/scheme_ble.h>

#define RMAKER_FW_VERSION "1.0.3"
#define RMAKER_MODEL "OurDeals-4CH"
// Set to 1 while debugging over serial; keep 0 for normal runs.
#define ENABLE_DEBUG_LOGS 0

#if ENABLE_DEBUG_LOGS
#define DBG_PRINTF(...) Serial.printf(__VA_ARGS__)
#define DBG_PRINTLN(msg) Serial.println(msg)
#else
#define DBG_PRINTF(...) do {} while (0)
#define DBG_PRINTLN(msg) do {} while (0)
#endif

Preferences pref;
Preferences wifiTxnPrefs;
Preferences deviceAuthPrefs;
Node my_node;

bool provisioning_in_progress = false;
bool provisioning_manager_initialized = false;
bool provisioning_failure_pending = false;
bool wifi_credential_transition_pending = false;
bool previous_wifi_config_available = false;
bool wifi_transition_loaded_from_nvs = false;
bool recovery_session_active = false;
bool new_wifi_credentials_received = false;
wifi_config_t previous_wifi_config = {};
uint32_t wifi_disconnected_since_ms = 0;
uint32_t last_recovery_start_attempt_ms = 0;
uint32_t recovery_wifi_quiesce_started_ms = 0;
uint32_t recovery_ble_started_ms = 0;
bool recovery_wifi_quiesce_pending = false;
// Let normal station auto-reconnect handle brief router/AP outages first.
const uint32_t BLE_RECOVERY_DELAY_MS = 120000;
const uint32_t BLE_RECOVERY_RETRY_MS = 30000;
const uint32_t BLE_RECOVERY_WINDOW_MS = 60000;
const uint32_t CMD_APPLY_DELAY_MS = 1000;
const uint32_t DIRECT_WIFI_CHANGE_TIMEOUT_MS = 20000;

// RainMaker custom Command-Response IDs (>= ESP_RMAKER_CMD_CUSTOM_START = 0x1000).
const uint16_t CMD_START_BLE_CHANGE_WIFI = 0x1001; // 4097
const uint16_t CMD_DIRECT_WIFI_CHANGE = 0x1002;    // 4098

bool ble_change_wifi_requested = false;
uint32_t ble_change_wifi_request_ms = 0;
bool direct_wifi_change_requested = false;
uint32_t direct_wifi_change_request_ms = 0;
bool direct_wifi_change_in_progress = false;
uint32_t direct_wifi_change_started_ms = 0;
char pending_wifi_ssid[33] = {};
char pending_wifi_pass[65] = {};

static uint8_t provisioning_service_uuid[16] = {
    0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
    0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02};

const char WIFI_TXN_NAMESPACE[] = "WifiTxn";
const char WIFI_TXN_CONFIG_KEY[] = "oldcfg";
const char WIFI_TXN_PENDING_KEY[] = "pending";

char nodeName[] = "Bedroom";
char deviceName_1[] = "Fan";
char deviceName_2[] = "Daylight";
char deviceName_3[] = "Star";
char deviceName_4[] = "Hall Light";
char pop[17] = {};
bool provisioning_pop_ready = false;
bool provisioning_pop_created = false;
char service_name[20] = "PROV_ArunArudra";

static uint8_t RelayPin1 = 23;
static uint8_t RelayPin2 = 22;
static uint8_t RelayPin3 = 21;
static uint8_t RelayPin4 = 19;
static uint8_t SwitchPin1 = 13;
static uint8_t SwitchPin2 = 12;
static uint8_t SwitchPin3 = 14;
static uint8_t SwitchPin4 = 27;
static uint8_t gpio_reset = 0;
static uint8_t wifiLed = 2;

// Work around Arduino-ESP32 3.3.12 Fan::standardFanDevice() bug: it passes
// raw priv_data instead of RMakerDevicePrivT*, causing a crash in write_callback.
static Device my_fan(deviceName_1, ESP_RMAKER_DEVICE_FAN, &RelayPin1);
static Switch my_switch2(deviceName_2, &RelayPin2);
static Switch my_switch3(deviceName_3, &RelayPin3);
static Switch my_switch4(deviceName_4, &RelayPin4);

bool toggleState_1 = 0;
bool toggleState_2 = 0;
bool toggleState_3 = 0;
bool toggleState_4 = 0;

// Reset Button Variables
unsigned long reset_btn_press_time = 0;
bool reset_btn_pressed = false;
bool reset_action_triggered = false;

void pollRockerSwitches();
bool readDebouncedInput(uint8_t pin);
void applyBootRelayStateWithoutFlicker();
void checkResetButton();
void startOfflineBleRecovery();
bool stagePreviousWifiConfig();
void restorePreviousWifiConfig(bool keepBackup = false);
void clearWifiTransition();
void loadWifiTransition();
bool loadOrCreateProvisioningPop();
void registerWifiCommands();
void processPendingWifiCommands();

const uint8_t rockerPins[4] = {SwitchPin1, SwitchPin2, SwitchPin3, SwitchPin4};
const uint8_t rockerIds[4] = {1, 2, 3, 4};
const char *relayPrefKeys[4] = {"Relay1", "Relay2", "Relay3", "Relay4"};
const char *rockerLevelPrefKeys[4] = {"SwL1", "SwL2", "SwL3", "SwL4"};
bool rockerLastRaw[4] = {HIGH, HIGH, HIGH, HIGH};
bool rockerStable[4] = {HIGH, HIGH, HIGH, HIGH};
unsigned long rockerLastEdgeMs[4] = {0, 0, 0, 0};
const unsigned long ROCKER_DEBOUNCE_MS = 20;

// ==========================================
//      RELAY LOGIC
// ==========================================

void initRelayOutputsSafeOff() {
  pinMode(RelayPin1, OUTPUT);
  pinMode(RelayPin2, OUTPUT);
  pinMode(RelayPin3, OUTPUT);
  pinMode(RelayPin4, OUTPUT);
  digitalWrite(RelayPin1, HIGH);
  digitalWrite(RelayPin2, HIGH);
  digitalWrite(RelayPin3, HIGH);
  digitalWrite(RelayPin4, HIGH);
}

void applySwitchState(int switch_num, bool new_state) {
  if (switch_num == 1) {
    toggleState_1 = new_state;
    digitalWrite(RelayPin1, !toggleState_1);
    pref.putBool("Relay1", toggleState_1);
    my_fan.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_1);
  } else if (switch_num == 2) {
    toggleState_2 = new_state;
    digitalWrite(RelayPin2, !toggleState_2);
    pref.putBool("Relay2", toggleState_2);
    my_switch2.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_2);
  } else if (switch_num == 3) {
    toggleState_3 = new_state;
    digitalWrite(RelayPin3, !toggleState_3);
    pref.putBool("Relay3", toggleState_3);
    my_switch3.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_3);
  } else if (switch_num == 4) {
    toggleState_4 = new_state;
    digitalWrite(RelayPin4, !toggleState_4);
    pref.putBool("Relay4", toggleState_4);
    my_switch4.updateAndReportParam(ESP_RMAKER_DEF_POWER_NAME, toggleState_4);
  }
}

bool readDebouncedInput(uint8_t pin) {
  bool first = digitalRead(pin);
  delay(5);
  bool second = digitalRead(pin);
  if (first == second)
    return second;
  delay(5);
  return digitalRead(pin);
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
    bool targetRelayState =
        usePhysicalState ? (currentLevel == LOW) : storedRelayState;
    applySwitchState(rockerIds[i], targetRelayState);
    rockerLastRaw[i] = currentLevel;
    rockerStable[i] = currentLevel;
    rockerLastEdgeMs[i] = now;
    pref.putBool(rockerLevelPrefKeys[i], currentLevel);
  }
}

void pollRockerSwitches() {
  unsigned long now = millis();
  for (int i = 0; i < 4; i++) {
    bool raw = digitalRead(rockerPins[i]);
    if (raw != rockerLastRaw[i]) {
      rockerLastRaw[i] = raw;
      rockerLastEdgeMs[i] = now;
    }
    if ((now - rockerLastEdgeMs[i]) >= ROCKER_DEBOUNCE_MS &&
        raw != rockerStable[i]) {
      rockerStable[i] = raw;
      bool logicalState = (rockerStable[i] == LOW);
      DBG_PRINTF("[ROCKER] ch=%u gpio=%u state=%s\n", rockerIds[i],
                 rockerPins[i], logicalState ? "ON" : "OFF");
      applySwitchState(rockerIds[i], logicalState);
      pref.putBool(rockerLevelPrefKeys[i], rockerStable[i]);
    }
  }
}

void write_callback(Device *device, Param *param, const param_val_t val,
                    void *priv_data, write_ctx_t *ctx) {
  const char *device_name = device->getDeviceName();
  const char *param_name = param->getParamName();
  DBG_PRINTF("[RMAKER] write device=\"%s\" param=\"%s\" bool=%d\n",
             device_name ? device_name : "(null)",
             param_name ? param_name : "(null)", val.val.b ? 1 : 0);

  if (strcmp(param_name, "Factory Reset") == 0 && val.val.b == true) {
    DBG_PRINTLN("[RMAKER] Factory Reset requested!");
    param->updateAndReport(val);
    delay(100);
    delay(1000);
    RMakerFactoryReset(2);
  }
  if (strcmp(device_name, deviceName_1) == 0 &&
      strcmp(param_name, "Power") == 0) {
    toggleState_1 = val.val.b;
    digitalWrite(RelayPin1, !toggleState_1);
    pref.putBool("Relay1", toggleState_1);
    DBG_PRINTF("[RELAY] %s -> GPIO %u = %s (level %s)\n", deviceName_1,
               RelayPin1, toggleState_1 ? "ON" : "OFF",
               !toggleState_1 ? "HIGH" : "LOW");
  } else if (strcmp(device_name, deviceName_2) == 0 &&
             strcmp(param_name, "Power") == 0) {
    toggleState_2 = val.val.b;
    digitalWrite(RelayPin2, !toggleState_2);
    pref.putBool("Relay2", toggleState_2);
    DBG_PRINTF("[RELAY] %s -> GPIO %u = %s (level %s)\n", deviceName_2,
               RelayPin2, toggleState_2 ? "ON" : "OFF",
               !toggleState_2 ? "HIGH" : "LOW");
  } else if (strcmp(device_name, deviceName_3) == 0 &&
             strcmp(param_name, "Power") == 0) {
    toggleState_3 = val.val.b;
    digitalWrite(RelayPin3, !toggleState_3);
    pref.putBool("Relay3", toggleState_3);
    DBG_PRINTF("[RELAY] %s -> GPIO %u = %s (level %s)\n", deviceName_3,
               RelayPin3, toggleState_3 ? "ON" : "OFF",
               !toggleState_3 ? "HIGH" : "LOW");
  } else if (strcmp(device_name, deviceName_4) == 0 &&
             strcmp(param_name, "Power") == 0) {
    toggleState_4 = val.val.b;
    digitalWrite(RelayPin4, !toggleState_4);
    pref.putBool("Relay4", toggleState_4);
    DBG_PRINTF("[RELAY] %s -> GPIO %u = %s (level %s)\n", deviceName_4,
               RelayPin4, toggleState_4 ? "ON" : "OFF",
               !toggleState_4 ? "HIGH" : "LOW");
  } else {
    DBG_PRINTF("[RMAKER] unhandled device=\"%s\" param=\"%s\"\n",
               device_name ? device_name : "(null)",
               param_name ? param_name : "(null)");
  }
  param->updateAndReport(val);
}

void startOfflineBleRecovery() {
  const uint32_t now = millis();
  if (provisioning_manager_initialized || provisioning_in_progress)
    return;
  if (!provisioning_pop_ready) {
    Serial.println("BLE recovery unavailable: provisioning credential could "
                   "not be loaded.");
    return;
  }
  if (!recovery_wifi_quiesce_pending) {
    if (last_recovery_start_attempt_ms != 0 &&
        now - last_recovery_start_attempt_ms < BLE_RECOVERY_RETRY_MS)
      return;
    last_recovery_start_attempt_ms = now;

    if (!wifi_credential_transition_pending && !stagePreviousWifiConfig()) {
      Serial.println("BLE recovery: unable to stage current Wi-Fi configuration");
      return;
    }

    // Arduino Wi-Fi auto-reconnect can keep STA in CONNECTING while the
    // provisioning manager tries to clear credentials. Stop that attempt
    // first; retain the saved credentials in NVS for rollback.
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    recovery_wifi_quiesce_started_ms = now;
    recovery_wifi_quiesce_pending = true;
    Serial.println("BLE recovery: stopping Wi-Fi reconnect before provisioning");
    return;
  }

  if (now - recovery_wifi_quiesce_started_ms < 750)
    return;
  recovery_wifi_quiesce_pending = false;

  network_prov_mgr_config_t config = {};
  config.scheme = network_prov_scheme_ble;
  config.scheme_event_handler.event_cb =
      network_prov_scheme_ble_event_cb_free_btdm;
  config.scheme_event_handler.user_data = nullptr;
  config.app_event_handler.event_cb = nullptr;
  config.app_event_handler.user_data = nullptr;

  if (network_prov_scheme_ble_set_service_uuid(provisioning_service_uuid) !=
      ESP_OK) {
    Serial.println("BLE recovery: unable to set provisioning service UUID");
    restorePreviousWifiConfig();
    return;
  }
  if (network_prov_mgr_init(config) != ESP_OK) {
    Serial.println("BLE recovery: provisioning manager init failed");
    restorePreviousWifiConfig();
    return;
  }
  network_prov_mgr_disable_auto_stop(10000);
  if (network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_1, pop,
                                          service_name, nullptr) != ESP_OK) {
    Serial.println(
        "BLE recovery failed to start; restoring saved Wi-Fi for auto-retry");
    network_prov_mgr_deinit();
    restorePreviousWifiConfig();
    return;
  }
  provisioning_manager_initialized = true;
  provisioning_in_progress = true;
  recovery_session_active = true;
  recovery_ble_started_ms = millis();
  new_wifi_credentials_received = false;
  Serial.printf("BLE recovery advertising as %s\n", service_name);
  WiFiProv.printQR(service_name, pop, "ble");
}

bool loadOrCreateProvisioningPop() {
  if (!deviceAuthPrefs.begin("DeviceAuth", false))
    return false;
  const size_t existingLength =
      deviceAuthPrefs.getString("prov_pop", pop, sizeof(pop));
  // Preferences::getString() returns the NVS length including the null byte.
  if (existingLength == 17 && pop[16] == '\0') {
    for (size_t i = 0; i < 16; ++i) {
      if (!isxdigit(static_cast<unsigned char>(pop[i]))) {
        pop[0] = '\0';
        break;
      }
    }
    if (pop[0] != '\0') {
      deviceAuthPrefs.end();
      return true;
    }
  }

  uint8_t randomBytes[8] = {};
  static const char hex[] = "0123456789ABCDEF";
  esp_fill_random(randomBytes, sizeof(randomBytes));
  for (size_t i = 0; i < sizeof(randomBytes); ++i) {
    pop[i * 2] = hex[randomBytes[i] >> 4];
    pop[i * 2 + 1] = hex[randomBytes[i] & 0x0F];
  }
  pop[16] = '\0';
  const bool saved = deviceAuthPrefs.putString("prov_pop", pop) == 16;
  deviceAuthPrefs.end();
  provisioning_pop_created = saved;
  return saved;
}

bool stagePreviousWifiConfig() {
  wifi_config_t current = {};
  if (esp_wifi_get_config(WIFI_IF_STA, &current) != ESP_OK)
    return false;

  wifi_credential_transition_pending = true;
  if (current.sta.ssid[0] == 0) {
    previous_wifi_config_available = false;
    return true;
  }

  wifiTxnPrefs.begin(WIFI_TXN_NAMESPACE, false);
  const size_t stored =
      wifiTxnPrefs.putBytes(WIFI_TXN_CONFIG_KEY, &current, sizeof(current));
  const bool pendingStored = wifiTxnPrefs.putBool(WIFI_TXN_PENDING_KEY, true);
  wifiTxnPrefs.end();
  if (stored != sizeof(current) || !pendingStored) {
    wifiTxnPrefs.begin(WIFI_TXN_NAMESPACE, false);
    wifiTxnPrefs.clear();
    wifiTxnPrefs.end();
    wifi_credential_transition_pending = false;
    previous_wifi_config_available = false;
    return false;
  }

  previous_wifi_config = current;
  previous_wifi_config_available = true;
  return true;
}

void loadWifiTransition() {
  wifiTxnPrefs.begin(WIFI_TXN_NAMESPACE, false);
  wifi_credential_transition_pending =
      wifiTxnPrefs.getBool(WIFI_TXN_PENDING_KEY, false);
  const size_t stored = wifiTxnPrefs.getBytes(
      WIFI_TXN_CONFIG_KEY, &previous_wifi_config, sizeof(previous_wifi_config));
  wifiTxnPrefs.end();
  previous_wifi_config_available = stored == sizeof(previous_wifi_config);
  wifi_transition_loaded_from_nvs = wifi_credential_transition_pending;
  if (!wifi_credential_transition_pending)
    previous_wifi_config_available = false;
}

void clearWifiTransition() {
  wifiTxnPrefs.begin(WIFI_TXN_NAMESPACE, false);
  wifiTxnPrefs.clear();
  wifiTxnPrefs.end();
  wifi_credential_transition_pending = false;
  previous_wifi_config_available = false;
  wifi_transition_loaded_from_nvs = false;
  memset(&previous_wifi_config, 0, sizeof(previous_wifi_config));
}

static esp_err_t makeCmdJsonReply(const char *json, void **out_data,
                                  size_t *out_len) {
  if (!out_data || !out_len || !json)
    return ESP_ERR_INVALID_ARG;
  char *copy = strdup(json);
  if (!copy)
    return ESP_ERR_NO_MEM;
  *out_data = copy;
  *out_len = strlen(copy);
  return ESP_OK;
}

static esp_err_t handleStartBleChangeWifiCmd(const void *in_data, size_t in_len,
                                             void **out_data, size_t *out_len,
                                             esp_rmaker_cmd_ctx_t *ctx,
                                             void *priv) {
  (void)in_data;
  (void)in_len;
  (void)ctx;
  (void)priv;
  if (provisioning_manager_initialized || provisioning_in_progress) {
    return makeCmdJsonReply(
        "{\"status\":\"already_active\",\"action\":\"ble_provisioning\"}",
        out_data, out_len);
  }
  if (direct_wifi_change_requested || direct_wifi_change_in_progress) {
    return makeCmdJsonReply(
        "{\"status\":\"busy\",\"error\":\"wifi_change_in_progress\"}",
        out_data, out_len);
  }
  if (!provisioning_pop_ready) {
    return makeCmdJsonReply(
        "{\"status\":\"error\",\"error\":\"pop_unavailable\"}", out_data,
        out_len);
  }
  ble_change_wifi_requested = true;
  ble_change_wifi_request_ms = millis();
  DBG_PRINTLN("[CMD] BLE Change Wi-Fi requested");
  return makeCmdJsonReply(
      "{\"status\":\"ok\",\"action\":\"ble_provisioning_starting\","
      "\"service\":\"PROV_ArunArudra\"}",
      out_data, out_len);
}

static esp_err_t handleDirectWifiChangeCmd(const void *in_data, size_t in_len,
                                           void **out_data, size_t *out_len,
                                           esp_rmaker_cmd_ctx_t *ctx,
                                           void *priv) {
  (void)ctx;
  (void)priv;
  if (provisioning_manager_initialized || provisioning_in_progress) {
    return makeCmdJsonReply(
        "{\"status\":\"busy\",\"error\":\"ble_provisioning_active\"}", out_data,
        out_len);
  }
  if (direct_wifi_change_requested || direct_wifi_change_in_progress) {
    return makeCmdJsonReply(
        "{\"status\":\"busy\",\"error\":\"wifi_change_in_progress\"}",
        out_data, out_len);
  }
  if (!in_data || in_len == 0) {
    return makeCmdJsonReply(
        "{\"status\":\"error\",\"error\":\"missing_json_payload\"}", out_data,
        out_len);
  }

  cJSON *root = cJSON_ParseWithLength(static_cast<const char *>(in_data), in_len);
  if (!root) {
    return makeCmdJsonReply("{\"status\":\"error\",\"error\":\"invalid_json\"}",
                            out_data, out_len);
  }

  const cJSON *ssidItem = cJSON_GetObjectItemCaseSensitive(root, "ssid");
  const cJSON *passItem = cJSON_GetObjectItemCaseSensitive(root, "password");
  if (!cJSON_IsString(ssidItem) || !ssidItem->valuestring) {
    cJSON_Delete(root);
    return makeCmdJsonReply("{\"status\":\"error\",\"error\":\"missing_ssid\"}",
                            out_data, out_len);
  }
  const size_t ssidLen = strlen(ssidItem->valuestring);
  if (ssidLen == 0 || ssidLen > 32) {
    cJSON_Delete(root);
    return makeCmdJsonReply(
        "{\"status\":\"error\",\"error\":\"invalid_ssid_length\"}", out_data,
        out_len);
  }

  const char *passStr = "";
  if (passItem != nullptr) {
    if (!cJSON_IsString(passItem) || !passItem->valuestring) {
      cJSON_Delete(root);
      return makeCmdJsonReply(
          "{\"status\":\"error\",\"error\":\"invalid_password_type\"}",
          out_data, out_len);
    }
    passStr = passItem->valuestring;
  }
  const size_t passLen = strlen(passStr);
  if (passLen > 63) {
    cJSON_Delete(root);
    return makeCmdJsonReply(
        "{\"status\":\"error\",\"error\":\"invalid_password_length\"}",
        out_data, out_len);
  }

  memcpy(pending_wifi_ssid, ssidItem->valuestring, ssidLen + 1);
  memcpy(pending_wifi_pass, passStr, passLen + 1);
  cJSON_Delete(root);

  direct_wifi_change_requested = true;
  direct_wifi_change_request_ms = millis();
  DBG_PRINTLN("[CMD] Direct Wi-Fi change requested");
  return makeCmdJsonReply(
      "{\"status\":\"ok\",\"action\":\"switching_wifi\",\"timeout_s\":20}",
      out_data, out_len);
}

void registerWifiCommands() {
  const uint8_t access =
      ESP_RMAKER_USER_ROLE_PRIMARY_USER | ESP_RMAKER_USER_ROLE_SUPER_ADMIN;
  esp_err_t err = esp_rmaker_cmd_register(
      CMD_START_BLE_CHANGE_WIFI, access, handleStartBleChangeWifiCmd, true,
      nullptr);
  if (err != ESP_OK) {
    DBG_PRINTF("[CMD] register 0x%04X failed: %s\n", CMD_START_BLE_CHANGE_WIFI,
               esp_err_to_name(err));
  }
  err = esp_rmaker_cmd_register(CMD_DIRECT_WIFI_CHANGE, access,
                                handleDirectWifiChangeCmd, true, nullptr);
  if (err != ESP_OK) {
    DBG_PRINTF("[CMD] register 0x%04X failed: %s\n", CMD_DIRECT_WIFI_CHANGE,
               esp_err_to_name(err));
  }
}

void processPendingWifiCommands() {
  const uint32_t now = millis();

  if (ble_change_wifi_requested &&
      now - ble_change_wifi_request_ms >= CMD_APPLY_DELAY_MS) {
    ble_change_wifi_requested = false;
    last_recovery_start_attempt_ms = 0;
    startOfflineBleRecovery();
  }
  // Complete the second step of BLE recovery startup after Wi-Fi quiesces,
  // without waiting for the 120 s offline disconnect timer.
  if (recovery_wifi_quiesce_pending) {
    startOfflineBleRecovery();
  }

  if (direct_wifi_change_requested &&
      now - direct_wifi_change_request_ms >= CMD_APPLY_DELAY_MS) {
    direct_wifi_change_requested = false;
    if (!stagePreviousWifiConfig()) {
      memset(pending_wifi_ssid, 0, sizeof(pending_wifi_ssid));
      memset(pending_wifi_pass, 0, sizeof(pending_wifi_pass));
      DBG_PRINTLN("[CMD] Failed to stage previous Wi-Fi config");
      return;
    }

    wifi_config_t newCfg = {};
    const size_t ssidLen = strlen(pending_wifi_ssid);
    const size_t passLen = strlen(pending_wifi_pass);
    memcpy(newCfg.sta.ssid, pending_wifi_ssid, ssidLen);
    memcpy(newCfg.sta.password, pending_wifi_pass, passLen);
    newCfg.sta.threshold.authmode =
        (passLen == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    memset(pending_wifi_ssid, 0, sizeof(pending_wifi_ssid));
    memset(pending_wifi_pass, 0, sizeof(pending_wifi_pass));

    WiFi.setAutoReconnect(true);
    WiFi.disconnect(false, false);
    const esp_err_t setErr = esp_wifi_set_config(WIFI_IF_STA, &newCfg);
    if (setErr != ESP_OK) {
      DBG_PRINTF("[CMD] esp_wifi_set_config failed: %s\n",
                 esp_err_to_name(setErr));
      restorePreviousWifiConfig();
      return;
    }
    direct_wifi_change_in_progress = true;
    direct_wifi_change_started_ms = now;
    wifi_disconnected_since_ms = now;
    WiFi.begin();
    DBG_PRINTLN("[CMD] Switching to new Wi-Fi credentials");
  }

  if (direct_wifi_change_in_progress &&
      now - direct_wifi_change_started_ms >= DIRECT_WIFI_CHANGE_TIMEOUT_MS) {
    direct_wifi_change_in_progress = false;
    DBG_PRINTLN("[CMD] New Wi-Fi timed out; rolling back");
    restorePreviousWifiConfig();
  }
}

void restorePreviousWifiConfig(bool keepBackup) {
  if (!wifi_credential_transition_pending)
    return;
  if (!previous_wifi_config_available) {
    clearWifiTransition();
    return;
  }

  recovery_wifi_quiesce_pending = false;
  WiFi.setAutoReconnect(true);
  WiFi.disconnect(false, false);
  const esp_err_t result =
      esp_wifi_set_config(WIFI_IF_STA, &previous_wifi_config);
  if (result != ESP_OK) {
    Serial.printf("Wi-Fi rollback failed: %s\n", esp_err_to_name(result));
    return;
  }
  if (!keepBackup)
    clearWifiTransition();
  WiFi.begin();
  wifi_disconnected_since_ms = millis();
  Serial.println(
      "Restored the previous Wi-Fi configuration after a failed transition.");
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
    provisioning_manager_initialized = true;
    network_prov_mgr_disable_auto_stop(10000);
    Serial.println("🔵 Provisioning Manager Initialized. Auto-stop disabled.");
    break;
  case ARDUINO_EVENT_PROV_CRED_RECV:
    new_wifi_credentials_received = true;
    Serial.println("\n===============================================");
    Serial.println("📱 APP ACTION: User clicked 'Start/Provision'!");
    Serial.println("✅ Received Wi-Fi Credentials from phone.");
    Serial.println("Wi-Fi credentials received; SSID omitted from logs.");
    Serial.println("===============================================\n");
    break;
  case ARDUINO_EVENT_WIFI_STA_CONNECTED:
    wifi_disconnected_since_ms = 0;
    Serial.println("🟢 Wi-Fi Connected Successfully!");
    digitalWrite(wifiLed, true);
    break;
  case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
    if (wifi_disconnected_since_ms == 0)
      wifi_disconnected_since_ms = millis();
    digitalWrite(wifiLed, false);
    Serial.print("❌ Wi-Fi Disconnected! Router Reason Code: ");
    Serial.println(sys_event->event_info.wifi_sta_disconnected.reason);
    break;
  case ARDUINO_EVENT_WIFI_STA_GOT_IP:
    WiFi.setAutoReconnect(true);
    direct_wifi_change_in_progress = false;
    if (wifi_credential_transition_pending &&
        (!recovery_session_active || new_wifi_credentials_received)) {
      clearWifiTransition();
    }
    break;
  case ARDUINO_EVENT_PROV_CRED_FAIL:
    provisioning_failure_pending = true;
    new_wifi_credentials_received = false;
    digitalWrite(wifiLed, false);
    Serial.print("❌ Provisioning Failed! Prov Reason: ");
    Serial.println(sys_event->event_info.prov_fail_reason);
    break;
  case ARDUINO_EVENT_PROV_CRED_SUCCESS:
    Serial.println("✅ Provisioning Credentials Accepted by Router! Stopping "
                   "provisioning.");
    WiFi.setAutoReconnect(true);
    network_prov_mgr_stop_provisioning();
    break;
  case ARDUINO_EVENT_PROV_END:
    Serial.println("🔵 Provisioning Ended.");
    provisioning_in_progress = false;
    break;
  case ARDUINO_EVENT_PROV_DEINIT:
    provisioning_manager_initialized = false;
    provisioning_in_progress = false;
    recovery_session_active = false;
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
      if (press_duration > 10000 && !reset_action_triggered) {
        reset_action_triggered = true;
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
      reset_action_triggered = false;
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
  provisioning_pop_ready = loadOrCreateProvisioningPop();
  if (!provisioning_pop_ready)
    Serial.println(
        "ERROR: unable to load/create device provisioning credential.");
  loadWifiTransition();
  if (wifi_transition_loaded_from_nvs && previous_wifi_config_available) {
    const esp_err_t restoreResult =
        esp_wifi_set_config(WIFI_IF_STA, &previous_wifi_config);
    if (restoreResult == ESP_OK) {
      Serial.println("Restored saved Wi-Fi configuration during boot.");
      clearWifiTransition();
      WiFi.setAutoReconnect(true);
    } else {
      Serial.printf("Boot Wi-Fi restore failed: %s\n",
                    esp_err_to_name(restoreResult));
    }
  }
  initRelayOutputsSafeOff();
  pinMode(wifiLed, OUTPUT);
  pinMode(SwitchPin1, INPUT_PULLUP);
  pinMode(SwitchPin2, INPUT_PULLUP);
  pinMode(SwitchPin3, INPUT_PULLUP);
  pinMode(SwitchPin4, INPUT_PULLUP);
  pinMode(gpio_reset, INPUT_PULLUP);

  RMaker.setTimeSync(true);
  my_node = RMaker.initNode(nodeName);
  my_node.addNodeAttr("fw_version", RMAKER_FW_VERSION);
  my_node.addNodeAttr("model", RMAKER_MODEL);
  my_fan.addNameParam();
  my_fan.addPowerParam(false);
  my_fan.assignPrimaryParam(my_fan.getParamByName(ESP_RMAKER_DEF_POWER_NAME));
  my_fan.addCb(write_callback);
  Param resetParam("Factory Reset", ESP_RMAKER_PARAM_TOGGLE, value(false),
                   PROP_FLAG_READ | PROP_FLAG_WRITE);
  resetParam.addUIType(ESP_RMAKER_UI_TOGGLE);
  my_fan.addParam(resetParam);
  my_node.addDevice(my_fan);
  my_switch2.addCb(write_callback);
  my_node.addDevice(my_switch2);
  my_switch3.addCb(write_callback);
  my_node.addDevice(my_switch3);
  my_switch4.addCb(write_callback);
  my_node.addDevice(my_switch4);

  applyBootRelayStateWithoutFlicker();
  WiFi.onEvent(sysProvEvent);

  // Keep the BLE controller available after provisioning so offline recovery
  // can restart the BLE service later. Classic Bluetooth memory is still freed.
  WiFiProv.initProvision(NETWORK_PROV_SCHEME_BLE,
                         NETWORK_PROV_SCHEME_HANDLER_FREE_BT);

  RMaker.start();
  registerWifiCommands();

  if (provisioning_pop_ready) {
    WiFiProv.beginProvision(NETWORK_PROV_SCHEME_BLE,
                            NETWORK_PROV_SCHEME_HANDLER_FREE_BT,
                            NETWORK_PROV_SECURITY_1, pop, service_name);
  }

  Serial.println("=================================================");
  Serial.printf(" Provisioning BLE Service: %s\n", service_name);
  DBG_PRINTF(" Node: %s\n", nodeName);
  DBG_PRINTF("   1: %-10s -> Relay GPIO %u (Rocker GPIO %u)\n", deviceName_1,
             RelayPin1, SwitchPin1);
  DBG_PRINTF("   2: %-10s -> Relay GPIO %u (Rocker GPIO %u)\n", deviceName_2,
             RelayPin2, SwitchPin2);
  DBG_PRINTF("   3: %-10s -> Relay GPIO %u (Rocker GPIO %u)\n", deviceName_3,
             RelayPin3, SwitchPin3);
  DBG_PRINTF("   4: %-10s -> Relay GPIO %u (Rocker GPIO %u)\n", deviceName_4,
             RelayPin4, SwitchPin4);
  Serial.println("=================================================");

  if (provisioning_pop_created)
    WiFiProv.printQR(service_name, pop, "ble");
}

void loop() {
  pollRockerSwitches();

  // New Non-Blocking Check
  checkResetButton();
  processPendingWifiCommands();

  // Give the RainMaker app a BLE recovery window. If nobody provisions during
  // that window, restore the saved network and let normal Wi-Fi reconnect run.
  if (recovery_session_active && provisioning_manager_initialized &&
      !new_wifi_credentials_received &&
      millis() - recovery_ble_started_ms >= BLE_RECOVERY_WINDOW_MS) {
    Serial.println(
        "BLE recovery window ended; restoring saved Wi-Fi for auto-retry");
    network_prov_mgr_deinit();
    provisioning_manager_initialized = false;
    provisioning_in_progress = false;
    recovery_session_active = false;
    recovery_wifi_quiesce_pending = false;
    restorePreviousWifiConfig();
  }

  if (WiFi.status() == WL_CONNECTED) {
    wifi_disconnected_since_ms = 0;
    digitalWrite(wifiLed, true);
  } else {
    if (wifi_disconnected_since_ms == 0)
      wifi_disconnected_since_ms = millis();
    digitalWrite(wifiLed, false);
    if (!provisioning_manager_initialized && !provisioning_in_progress &&
        !direct_wifi_change_in_progress && !direct_wifi_change_requested &&
        !ble_change_wifi_requested &&
        millis() - wifi_disconnected_since_ms >= BLE_RECOVERY_DELAY_MS) {
      if (wifi_transition_loaded_from_nvs) {
        restorePreviousWifiConfig();
      } else {
        startOfflineBleRecovery();
      }
    }
  }
  if (provisioning_failure_pending) {
    provisioning_failure_pending = false;
    const esp_err_t resetResult =
        network_prov_mgr_reset_wifi_sm_state_on_failure();
    if (resetResult != ESP_OK) {
      Serial.printf("Provisioning retry-state reset failed: %s\n",
                    esp_err_to_name(resetResult));
    }
    restorePreviousWifiConfig(true);
  }
  delay(2);
}
