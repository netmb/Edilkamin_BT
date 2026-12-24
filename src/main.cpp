#include <Arduino.h>
#include <ArduinoJson.h>
#include <Helper.h>
#include "FanControl.h"
#include "FanDiscovery.h"
#include "ModbusResponse.h"
#include "StoveProtocol.h"
#include "SensorDiscovery.h"
#include "FirmwareVersion.h"
#include "Diagnostics.h"
#include "DiagnosticDiscovery.h"
#include "AlarmReset.h"
#include "BleFrame.h"
#include <LittleFS.h>
#include <NimBLEDevice.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiManager.h>

#define DEBUG 1 // 0 = Off, 1 = Local, 2 = Telnet
#if DEBUG == 1
#define debug(x) Serial.print(x)
#define debugln(x) Serial.println(x)
#elif DEBUG == 2
#include <TelnetStream.h>
#define debug(x) TelnetStream.print(x)
#define debugln(x) TelnetStream.println(x)
#else
#define debug(x)
#define debugln(x)
#endif

const char *hostname = "edilkaminble";

char mqtt_server[40] = "";
char mqtt_port[6] = "1883";
char mqtt_user[32] = "";
char mqtt_pass[32] = "";
char ntp_server[40] = "pool.ntp.org";
char ntp_offset[8] = "7200";

// Flag for saving data
bool shouldSaveConfig = false;

// Callback notifying us of the need to save config
void saveConfigCallback() {
  Serial.println("Should save config");
  shouldSaveConfig = true;
}

enum states {
  START,
  BT_CONNECT_CHECK,
  BT_CHECK_ON_OFF_TIMES,
  CHECK_BT_WRITE_QUEUE,
  DO_NEXT_QUERY,
  BT_WRITE_REQUEST,
  AWAIT_BT_RESPONSE,
  PROCESSING_BT_RESPONSE,
  DONE_PROCESSING_BT_RESPONSE,
};

Helper h;
uint8_t status = START;
bool doBtConnect = true;
volatile bool btResponse = false;
volatile bool bleRequestPending = false;
static BLEUUID serviceUUID("abf0");
static BLEUUID charUUIDWrite("abf1");
static BLEUUID charUUIDRead("abf2");
static volatile bool bleDoConnect = false;
static volatile bool bleConnected = false;
static volatile bool bleScanRunning = false;
static bool bleDisconnectRequested = false;
static BLEAddress cachedBleAddress;
static bool hasCachedBleAddress = false;
static uint8_t bleDirectConnectFailures = 0;
static uint8_t bleScanFailures = 0;
static BLERemoteCharacteristic *pRemoteCharacteristicWrite = nullptr;
static BLERemoteCharacteristic *pRemoteCharacteristicRead = nullptr;
static BLEClient *pClient = nullptr;
unsigned long currentMillis = 0;
unsigned long msLastQuery = 0;
unsigned long msLastMqttConnect = 0;
unsigned long msLastMqttAttempt = 0;
unsigned long msLastBleAttempt = 0;
unsigned long writeTimestamp = 0;
unsigned long bleLastConnect = 0;
const unsigned long queryInterval = 1000;
const unsigned long responseTimeout = 2000;
const unsigned long mqttReconnectInterval = 5000;          // 5 sec backoff
const unsigned long mqttWatchdogTimeout = 5UL * 60 * 1000; // 5 min
const unsigned long bleRetryInterval = 5000;               // 5 sec
const unsigned long bleScanRetryInterval = 15000;          // 15 sec when stove absent
const unsigned long bleOnTime = 30UL * 1000;               // 30 sec
const unsigned long bleOffTime = 120UL * 1000;             // 2 min

FanControl fans;
bool btManualOff = false;
unsigned long bleLastSwitchOff = 0;
bool fanDiscoveryDirty = true;
bool staticDiscoveryDirty = true;
bool fan1PowerValid = false;
bool fan1PowerFresh = false;
// Bootstrap reads run once per connection, independently of the rotating poll.
const uint8_t fanRefreshComplete = 4;
uint8_t fanRefreshStep = fanRefreshComplete;
volatile bool bleDisconnected = false;
byte currentFan1Level = 0;
byte currentPowerLevel = 0;
bool automatic = false;
StoveProtocol::ControlTransaction controlTransaction;
Helper::btCmds transactionOp = Helper::NO_CMD;
bool sensorDiscoveryDirty = true;
bool sensorSeen[SensorDiscovery::Count] = {};
bool sensorValid[SensorDiscovery::Count] = {};
char sensorValues[SensorDiscovery::Count][32] = {};
unsigned long sensorUpdated[SensorDiscovery::Count] = {};
// Polls span several BLE windows; stale data must eventually become unavailable.
const unsigned long sensorMaxAge = 10UL * 60 * 1000;
AlarmReset::Transaction alarmReset;
bool diagnosticDiscoveryDirty = true;
bool alarmAvailabilityDirty = false;
bool alarmResultDirty = false;
bool diagnosticSeen[Diagnostics::Count] = {};
bool diagnosticValid[Diagnostics::Count] = {};
bool diagnosticDirty[Diagnostics::Count] = {};
char diagnosticValues[Diagnostics::Count][24] = {};
unsigned long diagnosticUpdated[Diagnostics::Count] = {};
unsigned diagnosticNext = 0;
bool diagnosticFullRefresh = true;
bool diagnosticBootPassDone = false;
int currentDiagnostic = -1;
unsigned long diagnosticLastRefresh = 0;
uint16_t bleMtu = 23;
bool operatingStateKnown = false;
uint8_t operatingState = 0xff;
unsigned long operatingStateUpdated = 0;
const char *alarmResetResult = "Idle";
static byte lastBtPacket[32];
static byte lastBtCommand[9];
static size_t lastBtCommandLength = 6;

struct btWriteMapping {
  Helper::btCmds name;
  byte cmd[6];
};

const uint8_t btWriteQueueLength = 10;
btWriteMapping btWriteQueue[btWriteQueueLength] = {};

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);
Helper::btCmds currentOp;

struct queryLookup {
  const Helper::btCmds name;
  const byte *cmd;
};
uint8_t queryIndex = 0;
const queryLookup queryQueue[] = {
    {Helper::READ_FIREPLACE_COMMANDS, h.readFireplaceCommands},
    {Helper::READ_ALARM, h.readAlarm},
    {Helper::READ_CANALIZED_2, h.readCanalized2},
    {Helper::READ_CANALIZED_3, h.readCanalized3},
    {Helper::READ_AUTOMATIC, h.readAutomatic},
    {Helper::READ_ON_OFF_CHRONO, h.readOnOffChrono},
    {Helper::READ_MAIN_ENV_TEMP, h.readMainEnvTemp},
    {Helper::READ_THERMOCOUPLE_TEMP, h.readThermocoupleTemperature},
    {Helper::READ_TEMPERATURE, h.readTemperature},
    {Helper::READ_FAN, h.readFan},
    {Helper::READ_NUMBER_FAN, h.readNumberFan},
    {Helper::READ_FAN_23, h.readFan23},
    {Helper::READ_RELAX, h.readRelax},
    {Helper::READ_FIREPLACE_MAIN_STATUS, h.readFireplaceMainStatus},
    {Helper::READ_FIREPLACE_STOVE_STATUS, h.readFireplaceStoveStatus},
    {Helper::READ_STANDBY_STATUS, h.readStandbyStatus},
    {Helper::READ_WARNING_FLAGS, h.readWarningFlags}};
const size_t queryQueueElements = sizeof(queryQueue) / sizeof(queryQueue[0]);

void publishFanAvailability() {
  for (uint8_t fan = 2; fan <= 3; ++fan) {
    char topic[80];
    snprintf(topic, sizeof(topic), "edilkamin/322707E4/fan%u_mode/availability", fan);
    mqttClient.publish(topic, fans.canAccept(fan) ? "ONLINE" : "OFFLINE", true);
  }
}

void publishExtraFanStates() {
  for (uint8_t fan = 2; fan <= 3; ++fan) {
    if (!fans.hasFan(fan))
      continue;
    char topic[80];
    snprintf(topic, sizeof(topic), "edilkamin/322707E4/fan%u_mode/state", fan);
    const byte level = fan == 2 ? fans.fan2() : fans.fan3();
    mqttClient.publish(topic, fans.pairValid() ? FanControl::mode(level) : "None",
                       true);
  }
  publishFanAvailability();
}

void publishFanDiscovery() {
  if (!mqttClient.connected())
    return;
  JsonDocument climate;
  if (!FanDiscovery::climate(climate, h.jsonAutodiscover, fans))
    return;
  String payload;
  serializeJson(climate, payload);
  bool success = mqttClient.publish(
      "homeassistant/climate/edilkamin_322707E4/config", payload.c_str(), true);
  for (uint8_t fan = 2; fan <= 3; ++fan) {
    char configTopic[96];
    snprintf(configTopic, sizeof(configTopic),
             "homeassistant/select/edilkamin_322707E4_fan%u/config", fan);
    // Do not delete retained entities merely because detection is not ready.
    if (!fans.equipmentKnown())
      continue;
    if (!fans.hasFan(fan)) {
      success = mqttClient.publish(configTopic, "", true) && success;
      char stateTopic[80];
      snprintf(stateTopic, sizeof(stateTopic),
               "edilkamin/322707E4/fan%u_mode/state", fan);
      success = mqttClient.publish(stateTopic, "", true) && success;
      continue;
    }
    JsonDocument config;
    FanDiscovery::extraFan(config, fan);
    payload = "";
    serializeJson(config, payload);
    success = mqttClient.publish(configTopic, payload.c_str(), true) && success;
  }
  fanDiscoveryDirty = !success;
  publishExtraFanStates();
}

void publishSensor(SensorDiscovery::Id id, const char *value) {
  if (!sensorSeen[id]) sensorDiscoveryDirty = true;
  sensorSeen[id] = sensorValid[id] = true;
  sensorUpdated[id] = millis();
  snprintf(sensorValues[id], sizeof(sensorValues[id]), "%s", value);
  char topic[100];
  SensorDiscovery::topic(topic, sizeof(topic), id, "state");
  const bool sent = mqttClient.publish(topic, value, true);
  SensorDiscovery::topic(topic, sizeof(topic), id, "availability");
  if (!mqttClient.publish(topic, sent ? "ONLINE" : "OFFLINE", true) || !sent)
    sensorDiscoveryDirty = true;
}

void invalidateSensor(SensorDiscovery::Id id) {
  sensorValid[id] = false;
  char topic[100];
  SensorDiscovery::topic(topic, sizeof(topic), id, "availability");
  if (!mqttClient.publish(topic, "OFFLINE", true)) sensorDiscoveryDirty = true;
}

void publishSensorDiscovery() {
  bool success = true;
  for (unsigned i = 0; i < SensorDiscovery::Count; ++i) {
    const auto id = static_cast<SensorDiscovery::Id>(i);
    char topic[100];
    bool sensorOk = true;
    // Never announce a temperature on a stove that has not returned this sensor.
    if (sensorSeen[i]) {
      JsonDocument config;
      SensorDiscovery::build(config, id);
      String payload;
      serializeJson(config, payload);
      SensorDiscovery::configTopic(topic, sizeof(topic), id);
      sensorOk = mqttClient.publish(topic, payload.c_str(), true) && sensorOk;
      SensorDiscovery::topic(topic, sizeof(topic), id, "state");
      sensorOk = mqttClient.publish(topic, sensorValues[i], true) && sensorOk;
    }
    SensorDiscovery::topic(topic, sizeof(topic), id, "availability");
    sensorOk = mqttClient.publish(topic, sensorValid[i] && sensorOk ? "ONLINE" : "OFFLINE", true) && sensorOk;
    success = sensorOk && success;
  }
  sensorDiscoveryDirty = !success;
}

void publishAlarmAvailability() {
  const bool available = operatingStateKnown && operatingState == 7 &&
      millis() - operatingStateUpdated < sensorMaxAge && !alarmReset.busy();
  alarmAvailabilityDirty = !mqttClient.publish(
      "edilkamin/322707E4/alarm_reset/availability",
      available ? "ONLINE" : "OFFLINE", true);
}

void publishAlarmResult() {
  switch (alarmReset.result()) {
  case AlarmReset::Result::Pending: alarmResetResult = "Pending"; break;
  case AlarmReset::Result::NotAlarm: alarmResetResult = "No active alarm"; break;
  case AlarmReset::Result::AlreadySet: alarmResetResult = "Reset already set"; break;
  case AlarmReset::Result::PowerOn: alarmResetResult = "Power command is on"; break;
  case AlarmReset::Result::Cleared: alarmResetResult = "Alarm cleared"; break;
  case AlarmReset::Result::StillActive: alarmResetResult = "Alarm active at verification"; break;
  case AlarmReset::Result::Failed: alarmResetResult = "Request failed"; break;
  }
  alarmResultDirty = !mqttClient.publish(
      "edilkamin/322707E4/alarm_reset_result/state", alarmResetResult, true);
  publishAlarmAvailability();
}

void invalidateDiagnostic(unsigned id) {
  diagnosticValid[id] = false;
  char topic[120];
  DiagnosticDiscovery::topic(topic, sizeof(topic), id, "availability");
  diagnosticDirty[id] = !mqttClient.publish(topic, "OFFLINE", true);
}

void invalidateDiagnosticsFor(uint16_t reg, uint16_t count) {
  for (unsigned i = 0; i < Diagnostics::Count; ++i)
    if (Diagnostics::fields[i].reg == reg && Diagnostics::fields[i].count == count)
      invalidateDiagnostic(i);
  if (reg == 0x0335 && count == 5) {
    for (unsigned p = 0; p < 5; ++p)
      invalidateDiagnostic(Diagnostics::WorkingHoursP1 + p);
  }
}

void publishDiagnostic(unsigned id, const char *value) {
  if (!diagnosticSeen[id]) diagnosticDiscoveryDirty = true;
  diagnosticSeen[id] = diagnosticValid[id] = true;
  diagnosticUpdated[id] = millis();
  snprintf(diagnosticValues[id], sizeof(diagnosticValues[id]), "%s", value);
  char topic[120];
  DiagnosticDiscovery::topic(topic, sizeof(topic), id, "state");
  const bool sent = mqttClient.publish(topic, value, true);
  DiagnosticDiscovery::topic(topic, sizeof(topic), id, "availability");
  const bool availSent = mqttClient.publish(topic, sent ? "ONLINE" : "OFFLINE", true);
  diagnosticDirty[id] = !(sent && availSent);
}

void refreshDiagnostics(bool full = true) {
  // A second press coalesces with the current pass; it cannot restart a read.
  if (diagnosticNext >= Diagnostics::Count && currentDiagnostic < 0) {
    diagnosticFullRefresh = full;
    diagnosticNext = 0;
    diagnosticLastRefresh = millis();
  } else if (full) {
    diagnosticFullRefresh = true;
  }
  if (!btManualOff) doBtConnect = true;
}

bool shouldSkipDiagnostic(unsigned id) {
  const auto &field = Diagnostics::fields[id];
  if (!diagnosticFullRefresh && field.kind == Diagnostics::Text)
    return true;
  // When MTU supports the 5-register working-hours block read, WorkingHoursTotal
  // populates P1..P5 in the same reply, saving 5 roundtrips.
  if (id >= Diagnostics::WorkingHoursP1 && id <= Diagnostics::WorkingHoursP5) {
    byte totalReq[6];
    Diagnostics::request(totalReq, Diagnostics::WorkingHoursTotal);
    const size_t expected = BleFrame::expectedResponseSize(totalReq);
    if (expected != 0 && expected + 3 <= bleMtu)
      return true;
  }
  // Avoid reading the same (reg, count) twice in one pass.
  for (unsigned prev = 0; prev < id; ++prev) {
    if (Diagnostics::fields[prev].reg == field.reg &&
        Diagnostics::fields[prev].count == field.count &&
        !shouldSkipDiagnostic(prev))
      return true;
  }
  // Operating status/alarm registers are already polled continuously by queryQueue.
  if (!diagnosticFullRefresh &&
      (field.reg == 0x02e4 || field.reg == 0x02e5 || field.reg == 0x02e6) &&
      field.count == 1 && diagnosticValid[id] &&
      millis() - diagnosticUpdated[id] < 60UL * 1000)
    return true;
  return false;
}

void decodeDiagnostics(const byte *frame) {
  const uint16_t reg = StoveProtocol::word(lastBtCommand + 2);
  const uint16_t count = StoveProtocol::word(lastBtCommand + 4);
  for (unsigned i = 0; i < Diagnostics::Count; ++i) {
    const auto &field = Diagnostics::fields[i];
    if (field.reg != reg || field.count != count) continue;
    char value[24];
    if (Diagnostics::decode(i, frame + 3, frame[2], value, sizeof(value)))
      publishDiagnostic(i, value);
    else
      invalidateDiagnostic(i);
  }
  if (reg == 0x0335 && count == 5 && frame[2] == 10) {
    for (unsigned p = 0; p < 5; ++p) {
      const unsigned id = Diagnostics::WorkingHoursP1 + p;
      char value[24];
      if (Diagnostics::decode(id, frame + 3 + p * 2, 2, value, sizeof(value)))
        publishDiagnostic(id, value);
      else
        invalidateDiagnostic(id);
    }
  }
  if (reg == 0x02e5 && count == 1) {
    operatingState = frame[3];
    operatingStateKnown = true;
    operatingStateUpdated = millis();
    publishAlarmAvailability();
  }
  if (reg == 0x02e6 && count == 1 && currentOp != Helper::READ_ALARM) {
    char value[8];
    snprintf(value, sizeof(value), "%u", frame[3]);
    publishSensor(SensorDiscovery::Alarm, value);
  }
}

void publishDiagnosticDiscovery() {
  bool success = true;
  char topic[120];
  String payload;
  JsonDocument config;
  for (unsigned i = 0; i < Diagnostics::Count; ++i) {
    bool itemOk = true;
    if (diagnosticSeen[i]) {
      DiagnosticDiscovery::build(config, i);
      payload = ""; serializeJson(config, payload);
      DiagnosticDiscovery::configTopic(topic, sizeof(topic), i);
      itemOk = mqttClient.publish(topic, payload.c_str(), true) && itemOk;
      DiagnosticDiscovery::topic(topic, sizeof(topic), i, "state");
      itemOk = mqttClient.publish(topic, diagnosticValues[i], true) && itemOk;
    }
    DiagnosticDiscovery::topic(topic, sizeof(topic), i, "availability");
    itemOk = mqttClient.publish(topic, diagnosticValid[i] && itemOk ? "ONLINE" : "OFFLINE", true) && itemOk;
    diagnosticDirty[i] = !itemOk;
    success = itemOk && success;
  }
  for (unsigned alarm = 0; alarm < 2; ++alarm) {
    DiagnosticDiscovery::button(config, alarm != 0);
    payload = ""; serializeJson(config, payload);
    success = mqttClient.publish(alarm ?
        "homeassistant/button/edilkamin_322707E4_alarm_reset/config" :
        "homeassistant/button/edilkamin_322707E4_diagnostics_refresh/config", payload.c_str(), true) && success;
  }
  DiagnosticDiscovery::result(config);
  payload = ""; serializeJson(config, payload);
  success = mqttClient.publish("homeassistant/sensor/edilkamin_322707E4_alarm_reset_result/config", payload.c_str(), true) && success;
  const bool resultSent = mqttClient.publish("edilkamin/322707E4/alarm_reset_result/state", alarmResetResult, true);
  alarmResultDirty = !resultSent;
  success = resultSent && success;
  diagnosticDiscoveryDirty = !success;
  publishAlarmAvailability();
}

void publishTemperature(const char *topic, const byte *data) {
  char value[12];
  StoveProtocol::temperature(StoveProtocol::word(data), value, sizeof(value));
  mqttClient.publish(topic, value, true);
}

void publishPowerPreset(byte level) {
  static const char *const presets[] = {
      nullptr, "Man. P1", "Man. P2", "Man. P3", "Man. P4", "Man. P5"};
  if (level >= 1 && level <= 5)
    mqttClient.publish("edilkamin/322707E4/preset_mode/state", presets[level], true);
}

void publishFan1Mode(byte level) {
  if (level >= 1 && level <= 6)
    mqttClient.publish("edilkamin/322707E4/fan_mode/state", FanControl::mode(level), true);
}

void hexDebug(byte *data, size_t length) {
#if DEBUG != 0
  char output[25];
  if (length > 12) length = 12;
  char *ptr = &output[0];
  for (size_t i = 0; i < length; i++) {
    ptr += snprintf(ptr, sizeof(output) - static_cast<size_t>(ptr - output),
                    "%02X", (int)data[i]);
  }
  *ptr = '\0';
  debug(output);
#else
  (void)data;
  (void)length;
#endif
}

bool queueBtCommand(Helper::btCmds name, const byte *cmd) {
  // Coalesce rapid target temperature updates (e.g. HA slider drags) in-place.
  if (name == Helper::SET_WRITE_NEW_TEMP) {
    for (uint8_t i = 0; i < btWriteQueueLength; i++) {
      if (btWriteQueue[i].name == Helper::SET_WRITE_NEW_TEMP) {
        memcpy(btWriteQueue[i].cmd, cmd, 6);
        if (!btManualOff) doBtConnect = true;
        return true;
      }
    }
  }
  for (uint8_t i = 0; i < btWriteQueueLength; i++) {
    if (btWriteQueue[i].name == Helper::NO_CMD) {
      btWriteQueue[i].name = name;
      memcpy(btWriteQueue[i].cmd, cmd, 6);
      debug(F(", queued at index:"));
      debug(i);
      debugln();
      if (!btManualOff) doBtConnect = true;
      return true;
    }
  }
  debugln(F("Command queue full: command rejected"));
  return false;
}

void nextQuery() {
  // Candidate channels follow the detected equipment; a valid sensor reply
  // is additionally required before discovery/state publication.
  while ((queryQueue[queryIndex].name == Helper::READ_FAN_23 && !fans.hasExtraFans()) ||
         (queryQueue[queryIndex].name == Helper::READ_CANALIZED_2 && !fans.hasFan(2)) ||
         (queryQueue[queryIndex].name == Helper::READ_CANALIZED_3 && !fans.hasFan(3)))
    queryIndex = (queryIndex + 1) % queryQueueElements;
  byte btCmd[6];
  debugln();
  debug(F("Next Query Command:"));
  debug(queryQueue[queryIndex].name);
  debug(F(",command:"));
  hexDebug((unsigned char *)queryQueue[queryIndex].cmd, 6);
  memcpy(btCmd, queryQueue[queryIndex].cmd, 6);
  queueBtCommand(queryQueue[queryIndex].name, btCmd);

  if (queryIndex < queryQueueElements - 1)
    queryIndex++;
  else
    queryIndex = 0;
}

bool writeQueueHasElements() {
  if (fanRefreshStep < fanRefreshComplete || fans.pending() || controlTransaction.pending() ||
      alarmReset.busy() || diagnosticNext < Diagnostics::Count)
    return true;
  for (uint8_t i = 0; i < btWriteQueueLength; i++) {
    if (btWriteQueue[i].name != Helper::NO_CMD)
      return true;
  }
  return false;
}

void handleBtFailure() {
  controlTransaction.cancel();
  if (alarmReset.busy()) {
    alarmReset.fail();
    publishAlarmResult();
  }
  if (lastBtCommand[1] == 3) {
    const uint16_t reg = StoveProtocol::word(lastBtCommand + 2);
    const uint16_t count = StoveProtocol::word(lastBtCommand + 4);
    invalidateDiagnosticsFor(reg, count);
  }
  currentDiagnostic = -1;
  if (lastBtCommand[1] == 3 && StoveProtocol::word(lastBtCommand + 2) == 0x02e5) {
    operatingStateKnown = false;
    publishAlarmAvailability();
  }
  if (currentOp == Helper::READ_ALARM) invalidateSensor(SensorDiscovery::Alarm);
  if (currentOp == Helper::READ_WARNING_FLAGS) {
    invalidateSensor(SensorDiscovery::Warnings);
    invalidateSensor(SensorDiscovery::PelletReserve);
  }
  if (currentOp == Helper::READ_CANALIZED_2) invalidateSensor(SensorDiscovery::Channel2);
  if (currentOp == Helper::READ_CANALIZED_3) invalidateSensor(SensorDiscovery::Channel3);
  if (currentOp == Helper::READ_FIREPLACE_MAIN_STATUS) invalidateSensor(SensorDiscovery::StatusCode);
  if (currentOp == Helper::READ_FAN || currentOp == Helper::READ_POWER ||
      currentOp == Helper::SET_FAN_1 || currentOp == Helper::SET_WRITE_NEW_POWER)
    fan1PowerFresh = false;
  if (currentOp == Helper::SET_FAN_2 || currentOp == Helper::SET_FAN_3 ||
      currentOp == Helper::READ_FAN_23) {
    fans.failWrite();
    publishExtraFanStates();
  }
  if (currentOp == Helper::READ_NUMBER_FAN) {
    fans.setEquipment(FanControl::UnknownEquipment);
    fanDiscoveryDirty = true;
    publishFanAvailability();
  }
  if (currentOp == Helper::READ_RELAX || currentOp == Helper::SET_RELAX_STATUS) {
    fans.cancelPending();
    fans.requireRefresh();
  }
}

static bool isDirectUserWrite(Helper::btCmds op) {
  return op == Helper::SET_ON_OFF ||
         op == Helper::SET_WRITE_NEW_TEMP ||
         op == Helper::SET_RELAX_STATUS ||
         op == Helper::SET_STANDBY_STATUS ||
         op == Helper::SET_ON_OFF_CHRONO ||
         op == Helper::SET_CHANGE_AUTO_SWITCH;
}

static bool dequeueBtWrite(bool directUserWriteOnly) {
  for (int i = 0; i < btWriteQueueLength; ++i) {
    if (btWriteQueue[i].name == Helper::NO_CMD)
      continue;
    if (directUserWriteOnly && !isDirectUserWrite(btWriteQueue[i].name))
      return false;
    currentOp = btWriteQueue[i].name;
    memcpy(lastBtCommand, btWriteQueue[i].cmd, 6);
    // Keep arrival order even when new MQTT commands arrive during a request.
    for (uint8_t j = i; j + 1 < btWriteQueueLength; ++j)
      btWriteQueue[j] = btWriteQueue[j + 1];
    btWriteQueue[btWriteQueueLength - 1].name = Helper::NO_CMD;
    --i; // The next candidate moved into this slot if validation rejects it.
    if (currentOp == Helper::SET_FAN_1) {
      if (!fan1PowerFresh || !fans.settingsFresh() || !fans.canAccept(1))
        continue;
      lastBtCommand[5] = currentPowerLevel;
    } else if (currentOp == Helper::SET_WRITE_NEW_POWER) {
      if (!fan1PowerFresh)
        continue;
      lastBtCommand[4] = currentFan1Level;
    }
    if (currentOp == Helper::SET_ON_OFF || currentOp == Helper::SET_ON_OFF_CHRONO ||
        currentOp == Helper::SET_WRITE_NEW_POWER) {
      transactionOp = currentOp;
      controlTransaction.begin(lastBtCommand);
      currentOp = transactionOp == Helper::SET_ON_OFF ? Helper::READ_FIREPLACE_COMMANDS :
                  transactionOp == Helper::SET_ON_OFF_CHRONO ? Helper::READ_ON_OFF_CHRONO :
                  Helper::SET_CHANGE_AUTO_SWITCH;
    }
    return true;
  }
  return false;
}

bool writeBtData() {
  currentDiagnostic = -1;
  lastBtCommandLength = 6;
  // Finish a confirmed prerequisite before any bootstrap or queued operation.
  bool selected = controlTransaction.take(lastBtCommand);
  if (selected) currentOp = transactionOp;
  if (!selected && alarmReset.requestReady()) {
    selected = alarmReset.take(lastBtCommand, lastBtCommandLength);
    if (selected) currentOp = Helper::ACKNOWLEDGE_ALARM;
  }
  // Execute fan-independent user commands immediately after BLE wake-up
  // instead of blocking them behind the multi-read fan bootstrap.
  if (!selected)
    selected = dequeueBtWrite(true);
  while (fanRefreshStep < fanRefreshComplete && !selected) {
    const uint8_t step = fanRefreshStep++;
    if (step == 0) {
      currentOp = Helper::READ_NUMBER_FAN;
      memcpy(lastBtCommand, h.readNumberFan, 6);
    } else if (step == 1) {
      currentOp = Helper::READ_RELAX;
      memcpy(lastBtCommand, h.readRelax, 6);
    } else if (step == 2) {
      currentOp = Helper::READ_FAN;
      memcpy(lastBtCommand, h.readFan, 6);
    } else if (fans.hasExtraFans()) {
      currentOp = Helper::READ_FAN_23;
      memcpy(lastBtCommand, h.readFan23, 6);
    } else {
      continue;
    }
    selected = true;
  }
  if (!selected)
    selected = dequeueBtWrite(false);
  if (!selected && fans.pending()) {
    selected = fans.beginWrite(lastBtCommand);
    currentOp = Helper::SET_FAN_2; // Both values use the same register/echo.
    if (!selected) {
      fans.cancelPending();
      debugln(F("Fan command cancelled: fresh settings unavailable or Relax active"));
    }
  }
  while (!selected && diagnosticNext < Diagnostics::Count) {
    const unsigned id = diagnosticNext++;
    if (shouldSkipDiagnostic(id))
      continue;
    Diagnostics::request(lastBtCommand, id);
    // The app negotiates a larger MTU for complete characteristic values.
    // Never turn an unsupported long notification into a disconnect loop.
    const size_t expected = BleFrame::expectedResponseSize(lastBtCommand);
    if (expected == 0 || expected + 3 > bleMtu) {
      invalidateDiagnosticsFor(StoveProtocol::word(lastBtCommand + 2),
                               StoveProtocol::word(lastBtCommand + 4));
      continue;
    }
    currentDiagnostic = static_cast<int>(id);
    currentOp = Helper::READ_DIAGNOSTIC;
    selected = true;
  }
  if (!selected && diagnosticNext >= Diagnostics::Count && !diagnosticBootPassDone) {
    diagnosticBootPassDone = true;
    diagnosticLastRefresh = millis();
  }
  if (!selected)
    return false;
  debug(F("-> Write cmd:"));
  debug(currentOp);
  debug(F(", data:"));
  hexDebug(lastBtCommand, lastBtCommandLength);
  debugln();
  if (!h.createBtPacket(lastBtCommand, lastBtCommandLength, lastBtPacket)) {
    handleBtFailure();
    return false;
  }
  bleRequestPending = true;
  if (!pRemoteCharacteristicWrite->writeValue(lastBtPacket, 32)) {
    bleRequestPending = false;
    handleBtFailure();
    pClient->disconnect();
    return false;
  }
  return true;
}
bool processBtResponseData(byte *btData, size_t length = 32) {
  debug(F("<- BLE frame bytes: "));
  debugln(length);
  debug(F("<- Read, data:"));
  Helper::structDatagram d;
  byte decrypted[BleFrame::MaxSize];
  if (!BleFrame::notificationSizeValid(length, lastBtCommand) ||
      !h.aesDecrypt(btData, decrypted, length)) return false;
  const Modbus::Response response =
      Modbus::validate(decrypted + 20, length - 20, lastBtCommand);
  if (response == Modbus::Response::Invalid) {
    debugln(F("Ignoring invalid/mismatched Modbus response"));
    return false;
  }
  if (response == Modbus::Response::Exception) {
    bleRequestPending = false;
    debug(F("Modbus exception: "));
    debugln(decrypted[22]);
    handleBtFailure();
    return true;
  }
  bleRequestPending = false;
  if (response == Modbus::Response::Read) decodeDiagnostics(decrypted + 20);
  currentDiagnostic = -1;
  if (currentOp == Helper::ACKNOWLEDGE_ALARM) {
    alarmReset.accept(decrypted + 20, length - 20);
    publishAlarmResult();
    return true;
  }
  controlTransaction.acknowledge(decrypted + 20);
  memcpy(&d, decrypted, sizeof(d));
  hexDebug(d.payload, 6);
  debugln();
  if (d.payload[1] == 6) { // Set Response
    debug(F("Set-Response for cmd:"));
    debug(currentOp);
    debug("; data:");
    hexDebug(d.payload, 6);
    debugln("");
    if (currentOp == Helper::SET_FAN_2 || currentOp == Helper::SET_FAN_3) {
      fans.updatePair(d.payload[4], d.payload[5]);
      publishExtraFanStates();
    } else if (currentOp == Helper::SET_ON_OFF) {
      mqttClient.publish("edilkamin/322707E4/hvac_mode/state",
                         (d.payload[5] & 1) ? "heat" : "off", true);
    } else if (currentOp == Helper::SET_RELAX_STATUS) {
      fans.setRelax(d.payload[4] != 0 || d.payload[5] != 0);
      publishFanAvailability();
      if (d.payload[4] == 0 && d.payload[5] == 0)
        mqttClient.publish("edilkamin/322707E4/relax/state", "OFF", true);
      else if (d.payload[4] == 1 && d.payload[5] == 1)
        mqttClient.publish("edilkamin/322707E4/relax/state", "ON", true);
    } else if (currentOp == Helper::SET_WRITE_NEW_POWER && !automatic) {
      currentFan1Level = d.payload[4];
      currentPowerLevel = d.payload[5];
      publishPowerPreset(d.payload[5]);
    } else if (currentOp == Helper::SET_FAN_1) {
      currentFan1Level = d.payload[4];
      currentPowerLevel = d.payload[5];
      publishFan1Mode(d.payload[4]);
    } else if (currentOp == Helper::SET_ON_OFF_CHRONO) {
      if (d.payload[5] == 0)
        mqttClient.publish("edilkamin/322707E4/chrono_mode/state", "OFF", true);
      else if (d.payload[5] == 1)
        mqttClient.publish("edilkamin/322707E4/chrono_mode/state", "ON", true);
    } else if (currentOp == Helper::SET_STANDBY_STATUS) {
      if (d.payload[4] == 0 && d.payload[5] == 0)
        mqttClient.publish("edilkamin/322707E4/standby/state", "OFF", true);
      else if (d.payload[4] == 1 && d.payload[5] == 0)
        mqttClient.publish("edilkamin/322707E4/standby/state", "ON", true);
    } else if (currentOp == Helper::SET_CHANGE_AUTO_SWITCH) {
      if (d.payload[4] == 0) {
        automatic = false;
        mqttClient.publish("edilkamin/322707E4/automatic_mode/state", "OFF", true);
      } else if (d.payload[4] == 1) {
        automatic = true;
        mqttClient.publish("edilkamin/322707E4/automatic_mode/state", "ON", true);
        mqttClient.publish("edilkamin/322707E4/preset_mode/state", "Auto", true);
      }
    } else if (currentOp == Helper::SET_WRITE_NEW_TEMP) {
      publishTemperature("edilkamin/322707E4/target_temperature/state", d.payload + 4);
    }
  } else if (d.payload[1] == 3) { // Query Response
    debug(F("Response for query-cmd:"));
    debug(currentOp);
    debug("; data:");
    hexDebug(d.payload, 6);

    debugln();
    if (currentOp == Helper::READ_FIREPLACE_COMMANDS) {
      mqttClient.publish("edilkamin/322707E4/hvac_mode/state",
                         (d.payload[4] & 1) ? "heat" : "off", true);
    } else if (currentOp == Helper::READ_ALARM) {
      char value[8];
      snprintf(value, sizeof(value), "%u", d.payload[3]);
      publishSensor(SensorDiscovery::Alarm, value);
    } else if (currentOp == Helper::READ_CANALIZED_2 || currentOp == Helper::READ_CANALIZED_3) {
      char value[12];
      StoveProtocol::temperature(StoveProtocol::word(d.payload + 3), value, sizeof(value));
      publishSensor(currentOp == Helper::READ_CANALIZED_2 ? SensorDiscovery::Channel2 :
                    SensorDiscovery::Channel3, value);
    } else if (currentOp == Helper::READ_NUMBER_FAN) {
      const byte previous = fans.equipment();
      fans.setEquipment(d.payload[4]);
      char code[4];
      snprintf(code, sizeof(code), "%u", d.payload[4]);
      mqttClient.publish("edilkamin/322707E4/fan_configuration/state", code, true);
      if (previous != fans.equipment())
        fanDiscoveryDirty = true;
      if (!fans.hasFan(2)) invalidateSensor(SensorDiscovery::Channel2);
      if (!fans.hasFan(3)) invalidateSensor(SensorDiscovery::Channel3);
      publishFanAvailability();
    } else if (currentOp == Helper::READ_FAN_23) {
      fans.updatePair(d.payload[3], d.payload[4]);
      publishExtraFanStates();
    } else if (currentOp == Helper::READ_AUTOMATIC) {
      if (d.payload[3] == 1) {
        automatic = true;
        mqttClient.publish("edilkamin/322707E4/automatic_mode/state", "ON", true);
        mqttClient.publish("edilkamin/322707E4/preset_mode/state", "Auto", true);
      } else if (d.payload[3] == 0) {
        automatic = false;
        mqttClient.publish("edilkamin/322707E4/automatic_mode/state", "OFF", true);
        if (fan1PowerValid) publishPowerPreset(currentPowerLevel);
      }
    } else if (currentOp == Helper::READ_POWER) {
      if (d.payload[4] <= 5) {
        currentPowerLevel = d.payload[4];
        if (!automatic) publishPowerPreset(d.payload[4]);
      }
    } else if (currentOp == Helper::READ_MAIN_ENV_TEMP) {
      publishTemperature("edilkamin/322707E4/temperature/state", d.payload + 3);
    } else if (currentOp == Helper::READ_THERMOCOUPLE_TEMP) {
      publishTemperature("edilkamin/322707E4/thermocouple_temperature/state", d.payload + 3);
    } else if (currentOp == Helper::READ_TEMPERATURE) {
      publishTemperature("edilkamin/322707E4/target_temperature/state", d.payload + 3);
    } else if (currentOp == Helper::READ_FAN) {
      currentFan1Level = d.payload[3];
      currentPowerLevel = d.payload[4];
      fan1PowerValid = fan1PowerFresh =
          currentFan1Level <= 6 && currentPowerLevel <= 5;
      publishFan1Mode(d.payload[3]);
      if (!automatic) publishPowerPreset(d.payload[4]);
    } else if (currentOp == Helper::READ_RELAX) {
      if (d.payload[4] <= 1) {
        fans.setRelax(d.payload[4] == 1);
        publishFanAvailability();
      } else {
        handleBtFailure();
      }
      if (d.payload[4] == 0)
        mqttClient.publish("edilkamin/322707E4/relax/state", "OFF", true);
      else if (d.payload[4] == 1)
        mqttClient.publish("edilkamin/322707E4/relax/state", "ON", true);
    } else if (currentOp == Helper::READ_STANDBY_STATUS) {
      if (d.payload[3] == 0)
        mqttClient.publish("edilkamin/322707E4/standby/state", "OFF", true);
      else if (d.payload[3] == 1)
        mqttClient.publish("edilkamin/322707E4/standby/state", "ON", true);
    } else if (currentOp == Helper::READ_ON_OFF_CHRONO) {
      if (d.payload[4] == 0)
        mqttClient.publish("edilkamin/322707E4/chrono_mode/state", "OFF", true);
      else if (d.payload[4] == 1)
        mqttClient.publish("edilkamin/322707E4/chrono_mode/state", "ON", true);
    } else if (currentOp == Helper::READ_FIREPLACE_MAIN_STATUS) {
      char value[64];
      StoveProtocol::statusText(d.payload[3], d.payload[4], value, sizeof(value));
      mqttClient.publish("edilkamin/322707E4/status/state", value, true);
      snprintf(value, sizeof(value), "%u/%u", d.payload[4], d.payload[3]);
      publishSensor(SensorDiscovery::StatusCode, value);
    } else if (currentOp == Helper::READ_WARNING_FLAGS) {
      // Two registers = four data bytes. d.payload has only six bytes total;
      // use the validated decrypted frame for the fourth data byte.
      const byte *data = decrypted + 23;
      const bool reserve = StoveProtocol::pelletReserve(data);
      mqttClient.publish("edilkamin/322707E4/pellet_level/state", reserve ? "Reserve" : "Ok", true);
      publishSensor(SensorDiscovery::PelletReserve, reserve ? "ON" : "OFF");
      char value[12];
      snprintf(value, sizeof(value), "%02X%02X%02X%02X", data[0], data[1], data[2], data[3]);
      publishSensor(SensorDiscovery::Warnings, value);
    }
  }
  if (diagnosticNext >= Diagnostics::Count && currentDiagnostic < 0 && !diagnosticBootPassDone) {
    diagnosticBootPassDone = true;
    diagnosticLastRefresh = millis();
  }
  return true;
}

// MQTT-Callback
void mqttCallback(String topic, byte *message, unsigned int length) {
  debugln();
  debug(F("MQTT-Message arrived with topic: "));
  debug(topic);
  debug(F(". Message: "));
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    // debug((char)message[i]);
    msg += (char)message[i];
  }
  if (msg.length() != strlen(msg.c_str())) return; // Reject embedded NUL payloads.
  debug(msg);
  const bool switchTopic = topic == "edilkamin/322707E4/automatic_mode/set" ||
      topic == "edilkamin/322707E4/relax/set" || topic == "edilkamin/322707E4/chrono_mode/set" ||
      topic == "edilkamin/322707E4/standby/set" || topic == "edilkamin/322707E4/bluetooth/set";
  if (switchTopic && msg != "ON" && msg != "OFF") return;
  // debugln("");
  byte btCmd[6];
  if (topic == "homeassistant/status") {
    if (msg == "online")
      fanDiscoveryDirty = staticDiscoveryDirty = sensorDiscoveryDirty =
          diagnosticDiscoveryDirty = true;
  } else if (topic == "edilkamin/322707E4/diagnostics/refresh") {
    if (msg == "PRESS") refreshDiagnostics(true);
  } else if (topic == "edilkamin/322707E4/alarm_reset/set") {
    if (msg != "PRESS" || controlTransaction.pending() || alarmReset.busy()) return;
    if (alarmReset.begin()) {
      if (!btManualOff) doBtConnect = true;
      publishAlarmResult();
    }
  } else if (topic == "edilkamin/322707E4/fan2_mode/set" ||
             topic == "edilkamin/322707E4/fan3_mode/set") {
    const byte fan = topic == "edilkamin/322707E4/fan2_mode/set" ? 2 : 3;
    if (!fans.request(fan, FanControl::parseMode(msg.c_str()))) {
      debugln(F("Rejected fan command: invalid mode, absent fan, or Relax active/unknown"));
      return;
    }
    // Also cancel a scheduled disconnect decided in the previous loop iteration.
    if (!btManualOff) doBtConnect = true;
    if (fanRefreshStep == fanRefreshComplete && !fans.ready() && bleConnected)
      fanRefreshStep = 0;
  } else if (topic == "edilkamin/322707E4/bluetooth/set") {
    if (msg == "ON") {
      btManualOff = false;
      doBtConnect = true;
    } else if (msg == "OFF") {
      btManualOff = true;
      doBtConnect = false;
      bleLastSwitchOff = millis();
      mqttClient.publish("edilkamin/322707E4/bluetooth/state", "OFF", true);
    }
  } else if (topic == "edilkamin/322707E4/hvac_mode/set") {
    if (msg != "heat" && msg != "off") return;
    memcpy(btCmd, h.setOnOff, 6);
    if (msg == "heat")
      btCmd[5] = 1;
    else if (msg == "off")
      btCmd[5] = 0;
    queueBtCommand(Helper::SET_ON_OFF, btCmd);
  } else if (topic == "edilkamin/322707E4/fan_mode/set") {
    const byte level = FanControl::parseMode(msg.c_str());
    if (!level || !fan1PowerValid || !fans.canAccept(1))
      return;
    memcpy(btCmd, h.setFan1, 6);
    btCmd[4] = level;
    btCmd[5] = currentPowerLevel;
    queueBtCommand(Helper::SET_FAN_1, btCmd);
    if (bleConnected && (!fan1PowerFresh || !fans.settingsFresh()) &&
        fanRefreshStep == fanRefreshComplete)
      fanRefreshStep = 0;
  } else if (topic == "edilkamin/322707E4/automatic_mode/set") {
    memcpy(btCmd, h.setChangeAutoSwitch, 6);
    if (msg == "ON")
      btCmd[4] = 1;
    else if (msg == "OFF")
      btCmd[4] = 0;
    queueBtCommand(Helper::SET_CHANGE_AUTO_SWITCH, btCmd);
  } else if (topic == "edilkamin/322707E4/preset_mode/set") {
    if (msg == "Auto") {
      memcpy(btCmd, h.setChangeAutoSwitch, 6);
      btCmd[4] = 1;
      queueBtCommand(Helper::SET_CHANGE_AUTO_SWITCH, btCmd);
    } else if (fan1PowerValid) {
      memcpy(btCmd, h.setWriteNewPower, 6);
      btCmd[4] = currentFan1Level;
      if (msg == "Man. P1")
        btCmd[5] = 1;
      else if (msg == "Man. P2")
        btCmd[5] = 2;
      else if (msg == "Man. P3")
        btCmd[5] = 3;
      else if (msg == "Man. P4")
        btCmd[5] = 4;
      else if (msg == "Man. P5")
        btCmd[5] = 5;
      else
        return;
      queueBtCommand(Helper::SET_WRITE_NEW_POWER, btCmd);
      if (bleConnected && !fan1PowerFresh && fanRefreshStep == fanRefreshComplete)
        fanRefreshStep = 0;
    }
  } else if (topic == "edilkamin/322707E4/target_temperature/set") {
    uint16_t t;
    if (!StoveProtocol::parseTemperature(msg.c_str(), t)) {
      debugln(F("Rejected temperature: expected decimal Celsius in range 5..35"));
      return;
    }
    memcpy(btCmd, h.setWriteNewTemperature, 6);
    btCmd[4] = (uint8_t)(t >> 8);
    btCmd[5] = (uint8_t)t;
    queueBtCommand(Helper::SET_WRITE_NEW_TEMP, btCmd);
  } else if (topic == "edilkamin/322707E4/relax/set") {
    memcpy(btCmd, h.setRelaxStatus, 6);
    if (msg == "ON") {
      btCmd[4] = 1;
      btCmd[5] = 1;
    } else if (msg == "OFF") {
      btCmd[4] = 0;
      btCmd[5] = 0;
    }
    queueBtCommand(Helper::SET_RELAX_STATUS, btCmd);
  } else if (topic == "edilkamin/322707E4/airkare/set") {
  } else if (topic == "edilkamin/322707E4/chrono_mode/set") {
    memcpy(btCmd, h.setOnOffChrono, 6);
    if (msg == "ON")
      btCmd[5] = 1;
    else if (msg == "OFF")
      btCmd[5] = 0;
    queueBtCommand(Helper::SET_ON_OFF_CHRONO, btCmd);
  } else if (topic == "edilkamin/322707E4/standby/set") {
    memcpy(btCmd, h.setStandbyStatus, 6);
    if (msg == "ON") {
      btCmd[4] = 1;
      btCmd[5] = 0;
    } else if (msg == "OFF") {
      btCmd[4] = 0;
      btCmd[5] = 0;
    }
    queueBtCommand(Helper::SET_STANDBY_STATUS, btCmd);
  }
}

void publishStaticDiscovery() {
  if (!mqttClient.connected()) return;
  bool success = true;
  success = mqttClient.publish(
      "homeassistant/switch/edilkamin_322707E4_automatic_mode/config",
      h.jsonAutodiscoverAutomaticMode, true) && success;
  success = mqttClient.publish(
      "homeassistant/switch/edilkamin_322707E4_relax/config",
      h.jsonAutodiscoverRelax, true) && success;
  success = mqttClient.publish(
      "homeassistant/switch/edilkamin_322707E4_chrono_mode/config",
      h.jsonAutodiscoverCronoMode, true) && success;
  success = mqttClient.publish(
      "homeassistant/switch/edilkamin_322707E4_standby/config",
      h.jsonAutodiscoverStandbyMode, true) && success;
  success = mqttClient.publish(
      "homeassistant/sensor/edilkamin_322707E4_status/config",
      h.jsonAutodiscoverStatus, true) && success;
  success = mqttClient.publish(
      "homeassistant/switch/edilkamin_322707E4_bluetooth/config",
      h.jsonAutodiscoverBluetooth, true) && success;
  success = mqttClient.publish(
      "homeassistant/sensor/edilkamin_322707E4_thermocouple_temp/config",
      h.jsonAutodiscoverThermocouple, true) && success;
  success = mqttClient.publish(
      "homeassistant/sensor/edilkamin_322707E4_pellet_level/config",
      h.jsonAutodiscoverPelletLevel, true) && success;
  staticDiscoveryDirty = !success;
}

static void clearRetainedCommandTopics() {
  static const char *const topics[] = {
      "edilkamin/322707E4/fan_mode/set",
      "edilkamin/322707E4/fan2_mode/set",
      "edilkamin/322707E4/fan3_mode/set",
      "edilkamin/322707E4/hvac_mode/set",
      "edilkamin/322707E4/preset_mode/set",
      "edilkamin/322707E4/target_temperature/set",
      "edilkamin/322707E4/relax/set",
      "edilkamin/322707E4/automatic_mode/set",
      "edilkamin/322707E4/chrono_mode/set",
      "edilkamin/322707E4/standby/set",
      "edilkamin/322707E4/bluetooth/set",
      "edilkamin/322707E4/diagnostics/refresh",
      "edilkamin/322707E4/alarm_reset/set"};
  for (size_t i = 0; i < sizeof(topics) / sizeof(topics[0]); ++i)
    mqttClient.publish(topics[i], "", true);
}

// MQTT reconnect
void mqttReconnect() {
  debug(F("Attempting MQTT connection..."));
  debug(F(" Server: "));
  debug(mqtt_server);
  debug(F(" User: "));
  debugln(mqtt_user);
  if (mqttClient.connect(hostname, mqtt_user, mqtt_pass,
                         "edilkamin/322707E4/bridge/availability", 1, true,
                         "OFFLINE")) {
    mqttClient.publish("edilkamin/322707E4/bridge/availability", "ONLINE", true);
    mqttClient.publish("edilkamin/322707E4/firmware_version/state", EDILKAMIN_VERSION, true);
    mqttClient.publish("edilkamin/322707E4/bluetooth/state",
                       bleConnected ? "ON" : "OFF", true);
    publishFanAvailability();
    fanDiscoveryDirty = staticDiscoveryDirty = sensorDiscoveryDirty =
        diagnosticDiscoveryDirty = true;
    msLastMqttConnect = millis(); // Reset watchdog on successful connect
    // Remove stale retained command messages from older firmware releases
    // before subscribing so reconnects never replay old stove/ignition commands.
    clearRetainedCommandTopics();
    debugln(F("Connected. Subscribing to topics..."));
    mqttClient.subscribe("edilkamin/322707E4/fan_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/fan2_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/fan3_mode/set", 1);
    mqttClient.subscribe("homeassistant/status", 1);
    mqttClient.subscribe("edilkamin/322707E4/hvac_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/preset_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/target_temperature/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/relax/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/automatic_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/chrono_mode/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/standby/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/bluetooth/set", 1);
    mqttClient.subscribe("edilkamin/322707E4/diagnostics/refresh", 1);
    mqttClient.subscribe("edilkamin/322707E4/alarm_reset/set", 1);

    debugln(F("Publishing Autodiscover Config to HA..."));
    publishFanDiscovery();
    publishStaticDiscovery();
  } else {
    debug(F("failed, rc="));
    debugln(mqttClient.state());
  }
}

static uint8_t btDataBuffer[BleFrame::MaxSize];
static size_t btDataLength = 0;
static portMUX_TYPE bleBufferMux = portMUX_INITIALIZER_UNLOCKED;

static void bleNotifyCallback(BLERemoteCharacteristic *pBLERemoteCharacteristic,
                              uint8_t *pData, size_t length, bool isNotify) {
  portENTER_CRITICAL(&bleBufferMux);
  if (bleRequestPending && !btResponse &&
      BleFrame::notificationSizeValid(length, lastBtCommand)) {
    memcpy(btDataBuffer, pData, length);
    btDataLength = length;
    btResponse = true;
  }
  portEXIT_CRITICAL(&bleBufferMux);
}

class MyClientCallback : public BLEClientCallbacks {
  void onConnect(BLEClient *pclient) {}

  void onDisconnect(BLEClient *pclient) {
    bleConnected = false;
    bleDisconnected = true;
  }
};

static MyClientCallback myClientCallback;

static void bleScanCompleteCallback(BLEScanResults) {
  bleScanRunning = false;
}

static void startBleScan() {
  if (bleScanRunning) return;
  BLEScan *pBLEScan = BLEDevice::getScan();
  if (pBLEScan->isScanning()) {
    bleScanRunning = true;
    return;
  }
  bleScanRunning = true;
  msLastBleAttempt = millis();
  if (pBLEScan->start(5, bleScanCompleteCallback, false)) {
    bleScanFailures = 0;
  } else {
    bleScanRunning = false;
    if (++bleScanFailures >= 5) {
      debugln(F("BLE scan failed repeatedly - ESP Restart..."));
      ESP.restart();
    }
  }
}

bool connectToServer() {
  BLEAddress targetAddress;
  bool haveAddress = false;
  portENTER_CRITICAL(&bleBufferMux);
  if (hasCachedBleAddress) {
    targetAddress = cachedBleAddress;
    haveAddress = true;
  }
  portEXIT_CRITICAL(&bleBufferMux);
  if (!haveAddress) return false;

  debug(F("Forming a connection to "));
  debugln(targetAddress.toString().c_str());

  if (pClient == nullptr) {
    pClient = BLEDevice::createClient();
    debugln(F(" - Created client"));
    pClient->setClientCallbacks(&myClientCallback, false);
    pClient->setConnectTimeout(5); // 5s instead of 30s default (keeps MQTT alive)
  }

  // Connect to the remote BLE Server.
  if (!pClient->connect(targetAddress)) {
    debugln(F(" - Failed to connect to server"));
    return false;
  }
  debugln(F(" - Connected to server"));

  // Obtain a reference to the service we are after in the remote BLE server.
  BLERemoteService *pRemoteService = pClient->getService(serviceUUID);
  if (pRemoteService == nullptr) {
    debug(F("Failed to find our service UUID: "));
    debugln(serviceUUID.toString().c_str());
    pClient->disconnect();
    return false;
  }
  debugln(F(" - Found our service"));

  // Obtain a reference to the characteristic in the service of the remote BLE
  // server.
  pRemoteCharacteristicWrite = pRemoteService->getCharacteristic(charUUIDWrite);
  pRemoteCharacteristicRead = pRemoteService->getCharacteristic(charUUIDRead);
  if (pRemoteCharacteristicWrite == nullptr ||
      pRemoteCharacteristicRead == nullptr) {
    debugln(F("Failed to find our characteristic UUID"));
    pClient->disconnect();
    return false;
  }
  debugln(F(" - Found our characteristic"));

  if (!pRemoteCharacteristicRead->canNotify() ||
      !pRemoteCharacteristicRead->subscribe(true, bleNotifyCallback, false)) {
    debugln(F("Failed to subscribe to read characteristic"));
    pClient->disconnect();
    return false;
  }

  bleConnected = true;
  bleDisconnectRequested = false;
  bleDirectConnectFailures = 0;
  bleMtu = pClient->getMTU();
  operatingStateKnown = false;
  publishAlarmAvailability();
  debug(F(" - Negotiated BLE MTU: "));
  debugln(bleMtu);
  bleDisconnected = false;
  bleLastConnect = millis();
  fans.requireRefresh();
  fan1PowerFresh = false;
  fanRefreshStep = 0;
  btResponse = false;
  bleRequestPending = false;
  status = CHECK_BT_WRITE_QUEUE;
  mqttClient.publish("edilkamin/322707E4/bluetooth/state", "ON", true);
  return true;
}

/**
 * Scan for BLE servers and find the first one that advertises the service we
 * are looking for.
 */
class MyAdvertisedDeviceCallbacks : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice *advertisedDevice) {
    if (advertisedDevice->haveServiceUUID() &&
        advertisedDevice->isAdvertisingService(serviceUUID)) {
      const BLEAddress addr = advertisedDevice->getAddress();
      BLEDevice::getScan()->stop();
      portENTER_CRITICAL(&bleBufferMux);
      cachedBleAddress = addr;
      hasCachedBleAddress = true;
      bleDirectConnectFailures = 0;
      bleDoConnect = true;
      bleScanRunning = false;
      portEXIT_CRITICAL(&bleBufferMux);
    }
  }
};

void setup() {
  Serial.begin(115200);
  Serial.println("Edilkamin_BT " EDILKAMIN_VERSION);

  // Check if Boot Button (GPIO 0) is pressed for factory reset
  pinMode(0, INPUT_PULLUP);
  // Wait to ensure it's a deliberate press (simple debounce/hold check)
  if (digitalRead(0) == LOW) {
    delay(500); // Wait 500ms
    if (digitalRead(0) == LOW) {
      Serial.println("Factory Reset initiated...");

      // Mount FS to delete config
      if (LittleFS.begin(true)) {
        if (LittleFS.exists("/config.json")) {
          LittleFS.remove("/config.json");
          Serial.println("Deleted config.json");
        }
        LittleFS.end();
      }

      WiFiManager wm;
      wm.resetSettings();
      Serial.println("WiFiManager settings reset");

      Serial.println("Restarting...");
      delay(1000);
      ESP.restart();
    }
  }

  // Mount LittleFS
  if (LittleFS.begin(true)) {
    Serial.println("mounted file system");
    if (LittleFS.exists("/config.json")) {
      // file exists, reading and loading
      Serial.println("reading config file");
      File configFile = LittleFS.open("/config.json", "r");
      if (configFile) {
        Serial.println("opened config file");
        JsonDocument json;
        DeserializationError error = deserializeJson(json, configFile);
        if (!error) {
          Serial.println("\nparsed json");
          strlcpy(mqtt_server, json["mqtt_server"] | "", sizeof(mqtt_server));
          strlcpy(mqtt_port, json["mqtt_port"] | "1883", sizeof(mqtt_port));
          strlcpy(mqtt_user, json["mqtt_user"] | "", sizeof(mqtt_user));
          strlcpy(mqtt_pass, json["mqtt_pass"] | "", sizeof(mqtt_pass));
          strlcpy(ntp_server, json["ntp_server"] | "pool.ntp.org", sizeof(ntp_server));
          strlcpy(ntp_offset, json["ntp_offset"] | "7200", sizeof(ntp_offset));
        } else {
          Serial.println("failed to load json config");
        }
        configFile.close();
      }
    }
  } else {
    Serial.println("failed to mount FS");
  }

  WiFiManagerParameter custom_mqtt_server("server", "mqtt server", mqtt_server,
                                          sizeof(mqtt_server) - 1);
  WiFiManagerParameter custom_mqtt_port("port", "mqtt port", mqtt_port,
                                        sizeof(mqtt_port) - 1);
  WiFiManagerParameter custom_mqtt_user("user", "mqtt user", mqtt_user,
                                        sizeof(mqtt_user) - 1);
  // Never render the saved MQTT password in cleartext into the open config AP HTML.
  WiFiManagerParameter custom_mqtt_pass("pass", "mqtt pass", "",
                                        sizeof(mqtt_pass) - 1,
                                        "type=\"password\" placeholder=\"(unchanged if empty)\"");
  WiFiManagerParameter custom_ntp_server("ntp", "ntp server", ntp_server,
                                         sizeof(ntp_server) - 1);
  WiFiManagerParameter custom_ntp_offset("ntp_offset", "ntp offset", ntp_offset,
                                         sizeof(ntp_offset) - 1);

  WiFiManager wifiManager;

  wifiManager.setSaveConfigCallback(saveConfigCallback);
  wifiManager.setConfigPortalTimeout(180); // Recover automatically after power outages
  wifiManager.addParameter(&custom_mqtt_server);
  wifiManager.addParameter(&custom_mqtt_port);
  wifiManager.addParameter(&custom_mqtt_user);
  wifiManager.addParameter(&custom_mqtt_pass);
  wifiManager.addParameter(&custom_ntp_server);
  wifiManager.addParameter(&custom_ntp_offset);

  wifiManager.setHostname(hostname);
  wifiManager.setTitle("Configuration");

  if (!wifiManager.autoConnect("Edilkamin_BT_AP")) {
    Serial.println("failed to connect and hit timeout");
    delay(3000);
    ESP.restart();
    delay(5000);
  }

  // If Wi-Fi connected but MQTT server has never been configured, open portal briefly.
  if (custom_mqtt_server.getValue()[0] == '\0' && mqtt_server[0] == '\0') {
    Serial.println("MQTT server not configured; opening config portal");
    wifiManager.startConfigPortal("Edilkamin_BT_AP");
  }

  Serial.println("connected.");

  strlcpy(mqtt_server, custom_mqtt_server.getValue(), sizeof(mqtt_server));
  strlcpy(mqtt_port, custom_mqtt_port.getValue(), sizeof(mqtt_port));
  strlcpy(mqtt_user, custom_mqtt_user.getValue(), sizeof(mqtt_user));
  if (custom_mqtt_pass.getValue()[0] != '\0')
    strlcpy(mqtt_pass, custom_mqtt_pass.getValue(), sizeof(mqtt_pass));
  strlcpy(ntp_server, custom_ntp_server.getValue(), sizeof(ntp_server));
  strlcpy(ntp_offset, custom_ntp_offset.getValue(), sizeof(ntp_offset));

  if (shouldSaveConfig) {
    Serial.println("saving config");
    JsonDocument json;
    json["mqtt_server"] = mqtt_server;
    json["mqtt_port"] = mqtt_port;
    json["mqtt_user"] = mqtt_user;
    json["mqtt_pass"] = mqtt_pass;
    json["ntp_server"] = ntp_server;
    json["ntp_offset"] = ntp_offset;

    File configFile = LittleFS.open("/config.json", "w");
    if (!configFile) {
      Serial.println("failed to open config file for writing");
    } else {
      serializeJson(json, configFile);
      configFile.close();
      Serial.println("config saved");
    }
  }

  int mqttPortNum = atoi(mqtt_port);
  if (mqttPortNum <= 0 || mqttPortNum > 65535) mqttPortNum = 1883;

  h.getNtpTime(ntp_server, atol(ntp_offset));
#if DEBUG == 2
  TelnetStream.begin();
#endif
  mqttClient.setServer(mqtt_server, static_cast<uint16_t>(mqttPortNum));
  mqttClient.setBufferSize(2048);
  mqttClient.setSocketTimeout(5);
  mqttClient.setCallback(mqttCallback);
  msLastMqttConnect = millis(); // Reset MQTT watchdog timer
  msLastMqttAttempt = msLastMqttConnect - mqttReconnectInterval;
  BLEDevice::init("");
  BLEDevice::setMTU(300);
  BLEScan *pBLEScan = BLEDevice::getScan();
  pBLEScan->setAdvertisedDeviceCallbacks(new MyAdvertisedDeviceCallbacks());
  pBLEScan->setInterval(1349);
  pBLEScan->setWindow(449);
  pBLEScan->setActiveScan(true);
  startBleScan();
}

void loop() {
  currentMillis = millis();
  if (bleDisconnected) {
    bleDisconnected = false;
    bleDisconnectRequested = false;
    debugln();
    debugln(F("BLE disconnected..."));
    if (bleRequestPending) handleBtFailure();
    controlTransaction.cancel();
    fans.failWrite();
    fans.requireRefresh();
    fan1PowerFresh = false;
    fanRefreshStep = fanRefreshComplete;
    btResponse = false;
    bleRequestPending = false;
    if (alarmReset.busy()) {
      alarmReset.fail();
      publishAlarmResult();
    }
    if (currentDiagnostic >= 0) {
      invalidateDiagnostic(static_cast<unsigned>(currentDiagnostic));
      currentDiagnostic = -1;
    }
    if (mqttClient.connected())
      mqttClient.publish("edilkamin/322707E4/bluetooth/state", "OFF", true);
    status = START;
  }

#if DEBUG == 2
  // Telnet-Terminal
  switch (TelnetStream.read()) {
  case 'c':
    debugln("Bye...");
    TelnetStream.flush();
    TelnetStream.stop();
    break;
  }
#endif

  // MQTT Watchdog - Reconnect with backoff; restart ESP only after prolonged outage
  if (!mqttClient.loop() || !mqttClient.connected()) {
    if (mqtt_server[0] != '\0' &&
        currentMillis - msLastMqttAttempt >= mqttReconnectInterval) {
      msLastMqttAttempt = currentMillis;
      mqttReconnect();
      currentMillis = millis();
    }
    if (!mqttClient.connected() &&
        (currentMillis - msLastMqttConnect >= mqttWatchdogTimeout)) {
      msLastMqttConnect = currentMillis;
      debugln(F("MQTT not connected watchdog triggered - ESP Restart..."));
      ESP.restart();
    }
  } else {
    msLastMqttConnect = currentMillis;
  }

  for (unsigned i = 0; i < SensorDiscovery::Count; ++i)
    if (sensorValid[i] && currentMillis - sensorUpdated[i] >= sensorMaxAge)
      invalidateSensor(static_cast<SensorDiscovery::Id>(i));
  for (unsigned i = 0; i < Diagnostics::Count; ++i)
    if (diagnosticValid[i] && Diagnostics::fields[i].kind != Diagnostics::Text &&
        currentMillis - diagnosticUpdated[i] >= sensorMaxAge)
      invalidateDiagnostic(i);
  if (diagnosticNext >= Diagnostics::Count && bleConnected &&
      currentMillis - diagnosticLastRefresh >= 5UL * 60 * 1000)
    refreshDiagnostics(false);
  if (operatingStateKnown && currentMillis - operatingStateUpdated >= sensorMaxAge) {
    operatingStateKnown = false;
    publishAlarmAvailability();
  }
  if (mqttClient.connected()) {
    if (staticDiscoveryDirty)
      publishStaticDiscovery();
    if (diagnosticDiscoveryDirty) {
      publishDiagnosticDiscovery();
    } else {
      for (unsigned i = 0; i < Diagnostics::Count; ++i) {
        if (!diagnosticDirty[i]) continue;
        char topic[120];
        bool ok = true;
        if (diagnosticSeen[i] && diagnosticValid[i]) {
          DiagnosticDiscovery::topic(topic, sizeof(topic), i, "state");
          ok = mqttClient.publish(topic, diagnosticValues[i], true) && ok;
        }
        DiagnosticDiscovery::topic(topic, sizeof(topic), i, "availability");
        ok = mqttClient.publish(topic, diagnosticValid[i] && ok ? "ONLINE" : "OFFLINE", true) && ok;
        diagnosticDirty[i] = !ok;
      }
      if (alarmResultDirty)
        alarmResultDirty = !mqttClient.publish(
            "edilkamin/322707E4/alarm_reset_result/state", alarmResetResult, true);
      if (alarmAvailabilityDirty)
        publishAlarmAvailability();
    }
    if (sensorDiscoveryDirty)
      publishSensorDiscovery();
    if (fanDiscoveryDirty)
      publishFanDiscovery();
  }

  if (bleDoConnect && !btManualOff) {
    bleDoConnect = false;
    msLastBleAttempt = currentMillis;
    if (connectToServer()) {
      debugln(F("We are now connected to the BLE Server."));
    } else {
      ++bleDirectConnectFailures;
      debugln(F("Failed to connect to the BLE-Server."));
    }
    currentMillis = millis();
  }

  if ((!doBtConnect || btManualOff) && bleConnected) {
    if (!bleDisconnectRequested && pClient != nullptr && pClient->isConnected()) {
      bleDisconnectRequested = true;
      pClient->disconnect();
      if (mqttClient.connected())
        mqttClient.publish("edilkamin/322707E4/bluetooth/state", "OFF", true);
    }
  } else if (!bleConnected && doBtConnect && !btManualOff && !bleScanRunning) {
    if (hasCachedBleAddress && bleDirectConnectFailures < 3) {
      if (currentMillis - msLastBleAttempt >= bleRetryInterval) {
        bleDoConnect = true;
      }
    } else if (currentMillis - msLastBleAttempt >= bleScanRetryInterval) {
      startBleScan();
    }
  }

  switch (status) {
  case START:
    status = CHECK_BT_WRITE_QUEUE;
    break;
  case DO_NEXT_QUERY:
    if (writeQueueHasElements()) {
      status = CHECK_BT_WRITE_QUEUE;
    } else if (currentMillis - msLastQuery >= queryInterval) {
      msLastQuery = currentMillis;
      nextQuery();
      status = CHECK_BT_WRITE_QUEUE;
    }
    break;
  case CHECK_BT_WRITE_QUEUE:
    if (writeQueueHasElements())
      status = BT_CONNECT_CHECK;
    else
      status = BT_CHECK_ON_OFF_TIMES;
    break;
  case BT_CHECK_ON_OFF_TIMES:
    if (writeQueueHasElements()) {
      status = BT_CONNECT_CHECK;
    } else if (bleConnected && currentMillis - bleLastConnect >= bleOnTime) {
      doBtConnect = false;
      bleLastSwitchOff = currentMillis;
      status = START;
    } else if (bleConnected) {
      status = DO_NEXT_QUERY;
    } else if (!bleConnected && !btManualOff &&
               currentMillis - bleLastSwitchOff >= bleOffTime) {
      debugln(F("Bluetooth wake up..."));
      status = DO_NEXT_QUERY;
    } else if (!bleConnected) {
      status = START;
    }
    break;
  case BT_CONNECT_CHECK:
    if (bleConnected)
      status = BT_WRITE_REQUEST;
    else {
      status = BT_CONNECT_CHECK;
      if (!btManualOff) {
        doBtConnect = true;
        bleLastConnect = currentMillis;
      }
    }
    break;
  case BT_WRITE_REQUEST:
    btResponse = false;
    if (!writeBtData()) {
      status = START;
      break;
    }
    writeTimestamp = currentMillis;
    status = AWAIT_BT_RESPONSE;
    break;
  case AWAIT_BT_RESPONSE:
    if (btResponse) {
      status = PROCESSING_BT_RESPONSE;
    } else if (currentMillis - writeTimestamp >= responseTimeout) {
      debug(F("Bluetooth Response Timeout for cmd "));
      debugln(currentOp);
      handleBtFailure();
      bleRequestPending = false;
      // Read replies contain no register address. Reset the link before the
      // next request so a delayed reply cannot confirm a different shared read.
      // Writes are not blindly repeated after an uncertain acknowledgement.
      if (pClient != nullptr) pClient->disconnect();
      status = START;
    }
    break;
  case PROCESSING_BT_RESPONSE: {
    byte response[BleFrame::MaxSize];
    portENTER_CRITICAL(&bleBufferMux);
    const size_t length = btDataLength;
    memcpy(response, btDataBuffer, length);
    btResponse = false;
    portEXIT_CRITICAL(&bleBufferMux);
    status = processBtResponseData(response, length) ? DONE_PROCESSING_BT_RESPONSE
                                          : AWAIT_BT_RESPONSE;
    break;
  }
  case DONE_PROCESSING_BT_RESPONSE:
    status = START;
    break;
  };
}
