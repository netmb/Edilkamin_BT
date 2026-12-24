#include "Helper.h"
#include "FanControl.h"
#include "StoveProtocol.h"
#include "SensorDiscovery.h"
#include "ModbusResponse.h"
#include "Diagnostics.h"
#include "DiagnosticDiscovery.h"
#include "AlarmReset.h"
#include "BleFrame.h"
#include <assert.h>
#include <map>
#include <string>
#include <vector>
#include <initializer_list>

struct String : std::string {
  using std::string::string;
  String(const std::string &value) : std::string(value) {}
  size_t write(uint8_t c) { push_back(static_cast<char>(c)); return 1; }
  size_t write(const uint8_t *data, size_t size) {
    append(reinterpret_cast<const char *>(data), size); return size;
  }
};
#define F(x) x
#define debug(...)
#define debugln(...)
struct WiFiClient {};
struct PubSubClient {
  std::map<std::string, std::string> states;
  std::map<std::string, bool> retained;
  bool isConnected = true;
  int failAtCall = -1;
  int publishCalls = 0;
  explicit PubSubClient(WiFiClient &) {}
  bool connected() const { return isConnected; }
  bool publish(const char *topic, const char *value, bool retain = false) {
    const int call = publishCalls++;
    if (failAtCall == call) return false;
    states[topic] = value;
    retained[topic] = retain;
    return true;
  }
};
struct Transport {
  std::vector<std::vector<byte>> writes;
  bool working = true;
  bool disconnected = false;
  bool writeValue(const byte *data, size_t) {
    if (!working) return false;
    writes.emplace_back(data, data + (data[1] == 0x10 ? 9 : 6));
    return true;
  }
  void disconnect() { disconnected = true; }
} transport;
Transport *pRemoteCharacteristicWrite = &transport, *pClient = &transport;
Helper h;
bool doBtConnect = true, bleConnected = true;
bool bleRequestPending = false;
unsigned long fakeMillis = 0;
unsigned long millis() { return fakeMillis; }
void hexDebug(byte *, size_t) {}
// Only encryption/physical transport is mocked; production protocol validation,
// MQTT callback, queue selection and response processing are compiled below.
bool Helper::createBtPacket(byte *cmd, size_t len, byte *out) {
  memset(out, 0, 32);
  memcpy(out, cmd, len);
  return true;
}
bool Helper::aesDecrypt(const byte *input, byte *output, size_t length) {
  memcpy(output, input, length);
  return true;
}
#include "firmware_under_test.inc"

static void reset() {
  for (auto &entry : btWriteQueue) entry.name = Helper::NO_CMD;
  btManualOff = false;
  doBtConnect = true;
  bleConnected = true;
  controlTransaction.cancel();
  alarmReset = AlarmReset::Transaction();
  diagnosticNext = Diagnostics::Count;
  diagnosticFullRefresh = true;
  diagnosticBootPassDone = false;
  currentDiagnostic = -1;
  bleMtu = 300;
  operatingStateKnown = false;
  memset(diagnosticSeen, 0, sizeof(diagnosticSeen));
  memset(diagnosticValid, 0, sizeof(diagnosticValid));
  memset(diagnosticDirty, 0, sizeof(diagnosticDirty));
  fanRefreshStep = fanRefreshComplete;
  fans = FanControl();
  fans.setEquipment(3);
  fans.setRelax(false);
  fans.updatePair(2, 3);
  fan1PowerValid = fan1PowerFresh = true;
  currentFan1Level = 6;
  currentPowerLevel = 2;
  automatic = false;
  mqttClient.states.clear();
  mqttClient.retained.clear();
  mqttClient.isConnected = true;
  mqttClient.failAtCall = -1;
  mqttClient.publishCalls = 0;
  transport.writes.clear();
  transport.working = true;
  transport.disconnected = false;
  memset(sensorSeen, 0, sizeof(sensorSeen));
  memset(sensorValid, 0, sizeof(sensorValid));
}
static void mqtt(const char *topic, const std::string &value) {
  mqttCallback(String("edilkamin/322707E4/") + topic,
               reinterpret_cast<byte *>(const_cast<char *>(value.data())), value.size());
}
static void sent(std::initializer_list<byte> command) {
  assert(!transport.writes.empty());
  assert(transport.writes.back() == std::vector<byte>(command));
}
static bool reply(std::initializer_list<byte> frame, bool corrupt = false) {
  byte buffer[BleFrame::MaxSize] = {};
  const size_t length = ((frame.size() + 22) / 16 + 1) * 16;
  assert(length <= sizeof(buffer));
  memcpy(buffer + 20, frame.begin(), frame.size());
  const auto crc = Modbus::crc16(buffer + 20, frame.size());
  buffer[20 + frame.size()] = (crc & 0xff) ^ (corrupt ? 1 : 0);
  buffer[21 + frame.size()] = crc >> 8;
  return processBtResponseData(buffer, length);
}
static std::string state(const char *suffix) {
  return mqttClient.states[std::string("edilkamin/322707E4/") + suffix];
}
int main() {
  reset();
  for (auto topic : {"hvac_mode/set", "automatic_mode/set", "relax/set",
                     "chrono_mode/set", "standby/set", "bluetooth/set",
                     "fan_mode/set", "preset_mode/set", "target_temperature/set"}) {
    mqtt(topic, "garbage");
    assert(!writeQueueHasElements());
    mqtt(topic, "");
    assert(!writeQueueHasElements());
  }
  mqtt("hvac_mode/set", std::string("heat\0off", 8));
  assert(!writeQueueHasElements());
  for (auto value : {"24", "24.0", "24.00"}) {
    mqtt("target_temperature/set", value);
    assert(writeBtData());
    sent({1, 6, 5, 37, 0, 240});
    assert(reply({1, 6, 5, 37, 0, 240}));
    assert(state("target_temperature/state") == "24.0");
  }
  mqtt("target_temperature/set", "24.50");
  assert(writeBtData()); sent({1, 6, 5, 37, 0, 245});
  assert(reply({1, 6, 5, 37, 0, 245}));
  mqtt("standby/set", "ON");
  assert(writeBtData()); sent({1, 6, 5, 44, 1, 0});
  assert(reply({1, 6, 5, 44, 1, 0}));
  assert(state("standby/state") == "ON");

  reset();
  mqtt("hvac_mode/set", "heat");
  mqtt("chrono_mode/set", "ON");
  assert(writeBtData()); sent({1, 3, 3, 28, 0, 1});
  mqtt("hvac_mode/set", "off"); // Must remain behind the older Chrono request.
  assert(!reply({1, 3, 2, 4, 0xa0}, true)); // No transition on a bad CRC.
  assert(controlTransaction.pending());
  assert(reply({1, 3, 2, 4, 0xa0}));
  fanRefreshStep = 0; // A fan refresh cannot interrupt a prepared shared write.
  assert(writeBtData()); sent({1, 6, 3, 28, 4, 0xa1});
  assert(reply({1, 6, 3, 28, 4, 0xa1}));
  assert(state("hvac_mode/state") == "heat");
  fanRefreshStep = fanRefreshComplete;
  assert(writeBtData()); sent({1, 3, 5, 34, 0, 1});
  assert(reply({1, 3, 2, 9, 0}));
  assert(writeBtData()); sent({1, 6, 5, 34, 9, 1});
  assert(reply({1, 6, 5, 34, 9, 1}));
  assert(writeBtData()); sent({1, 3, 3, 28, 0, 1});
  assert(reply({1, 3, 2, 0x55, 0xff}));
  assert(writeBtData()); sent({1, 6, 3, 28, 0x55, 0xfe});
  assert(reply({1, 6, 3, 28, 0x55, 0xfe}));
  assert(state("hvac_mode/state") == "off");
  assert(!writeQueueHasElements());

  reset();
  mqtt("chrono_mode/set", "OFF");
  assert(writeBtData());
  assert(reply({1, 0x83, 2})); // Unsupported register cancels the dependent write.
  assert(!controlTransaction.pending());
  assert(!writeBtData());
  mqtt("hvac_mode/set", "heat");
  assert(writeBtData());
  handleBtFailure(); // Timeout handler must cancel the same transaction.
  assert(!writeBtData());
  mqtt("hvac_mode/set", "heat");
  transport.working = false;
  assert(!writeBtData());
  assert(transport.disconnected && !controlTransaction.pending());

  reset();
  automatic = true;
  mqtt("preset_mode/set", "Man. P4");
  assert(writeBtData()); sent({1, 6, 5, 35, 0, 1});
  assert(!reply({1, 6, 5, 35, 1, 1})); // Wrong echo cannot unlock the power write.
  assert(reply({1, 6, 5, 35, 0, 1}));
  assert(!automatic);
  assert(writeBtData()); sent({1, 6, 5, 41, 6, 4});
  assert(reply({1, 6, 5, 41, 6, 4}));
  assert(state("preset_mode/state") == "Man. P4");
  mqtt("preset_mode/set", "Man. P1");
  assert(writeBtData());
  handleBtFailure();
  assert(!writeBtData()); // No power write after a missing Automatic-OFF echo.

  reset();
  queueBtCommand(Helper::READ_MAIN_ENV_TEMP, h.readMainEnvTemp);
  assert(writeBtData()); assert(reply({1, 3, 2, 1, 44}));
  assert(state("temperature/state") == "30.0");
  queueBtCommand(Helper::READ_MAIN_ENV_TEMP, h.readMainEnvTemp);
  assert(writeBtData()); assert(reply({1, 3, 2, 1, 0}));
  assert(state("temperature/state") == "25.6");
  queueBtCommand(Helper::READ_MAIN_ENV_TEMP, h.readMainEnvTemp);
  assert(writeBtData()); assert(reply({1, 3, 2, 0, 0}));
  assert(state("temperature/state") == "0.0");
  queueBtCommand(Helper::READ_FIREPLACE_COMMANDS, h.readFireplaceCommands);
  assert(writeBtData()); assert(reply({1, 3, 2, 4, 0x81}));
  assert(state("hvac_mode/state") == "heat");
  queueBtCommand(Helper::READ_ALARM, h.readAlarm);
  assert(writeBtData()); assert(reply({1, 3, 2, 12, 99}));
  assert(state("alarm_code/state") == "12");
  queueBtCommand(Helper::READ_WARNING_FLAGS, h.readWarningFlags);
  assert(writeBtData()); assert(reply({1, 3, 4, 0x10, 5, 0x80, 0x20}));
  assert(state("warning_flags/state") == "10058020");
  assert(state("pellet_reserve/state") == "ON");
  assert(state("pellet_level/state") == "Reserve");
  queueBtCommand(Helper::READ_WARNING_FLAGS, h.readWarningFlags);
  assert(writeBtData()); assert(reply({1, 3, 4, 0x10, 1, 0x80, 0x20}));
  assert(state("pellet_reserve/state") == "OFF");
  assert(state("pellet_level/state") == "Ok");
  queueBtCommand(Helper::READ_CANALIZED_2, h.readCanalized2);
  assert(writeBtData()); assert(reply({1, 3, 2, 1, 44}));
  assert(state("channel2_temperature/state") == "30.0");
  assert(sensorSeen[SensorDiscovery::Channel2] && sensorValid[SensorDiscovery::Channel2]);
  queueBtCommand(Helper::READ_CANALIZED_2, h.readCanalized2);
  assert(writeBtData()); assert(reply({1, 0x83, 2}));
  assert(state("channel2_temperature/availability") == "OFFLINE");
  assert(!sensorValid[SensorDiscovery::Channel2]);
  queueBtCommand(Helper::READ_CANALIZED_3, h.readCanalized3);
  assert(writeBtData()); assert(reply({1, 3, 2, 0, 215}));
  assert(state("channel3_temperature/state") == "21.5");
  queueBtCommand(Helper::READ_FIREPLACE_MAIN_STATUS, h.readFireplaceMainStatus);
  assert(writeBtData()); assert(reply({1, 3, 2, 0, 5}));
  assert(state("status/state") == "Final cleaning");
  assert(state("status_code/state") == "5/0");
  queueBtCommand(Helper::READ_FIREPLACE_MAIN_STATUS, h.readFireplaceMainStatus);
  assert(writeBtData()); assert(reply({1, 3, 2, 9, 123}));
  assert(state("status/state") == "Unknown (main=123, sub=9)");

  reset();
  mqtt("diagnostics/refresh", "invalid");
  assert(!writeQueueHasElements());
  mqtt("diagnostics/refresh", "PRESS");
  assert(writeBtData()); sent({1, 3, 0, 0x0a, 0, 8});
  assert(!reply({1,3,16,'2','1','4','3','6','5','8','7',0,0,0,0,0,0,0,0}, true));
  assert(!diagnosticSeen[Diagnostics::MotherboardSerial]);
  assert(reply({1,3,16,'2','1','4','3','6','5','8','7',0,0,0,0,0,0,0,0}));
  assert(state("motherboard_serial/state") == "12345678");
  assert(writeBtData()); sent({1,3,0,0x12,0,8});
  assert(reply({1,3,16,'X','L','3','0','0','2','2',' ', '0','.',0,0,0,0,0,0}));
  assert(state("motherboard_name/state") == "LX0320 2.0");
  publishDiagnosticDiscovery();
  JsonDocument config;
  assert(!deserializeJson(config, mqttClient.states["homeassistant/sensor/edilkamin_322707E4_motherboard_name/config"]));
  assert(config["entity_category"] == "diagnostic");
  assert(config["state_topic"] == "edilkamin/322707E4/motherboard_name/state");
  // A real Modbus exception on a long read still fits a 32-byte notification.
  assert(writeBtData()); sent({1,3,0,0x1a,0,8});
  assert(reply({1,0x83,2}));
  assert(!diagnosticValid[Diagnostics::MotherboardBootloader]);
  assert(writeBtData()); sent({1,3,0,0x22,0,8});

  reset();
  bleMtu = 23;
  mqtt("diagnostics/refresh", "PRESS");
  assert(!writeBtData());
  assert(transport.writes.empty() && diagnosticNext == Diagnostics::Count);

  reset();
  mqtt("diagnostics/refresh", "PRESS");
  assert(fans.request(2, 4));
  assert(writeBtData()); sent({1,6,5,42,2,4});
  assert(reply({1,6,5,42,2,4}));
  assert(diagnosticNext == 0); // User controls precede background diagnostics.

  reset();
  queueBtCommand(Helper::READ_FIREPLACE_STOVE_STATUS, h.readFireplaceStoveStatus);
  assert(writeBtData()); assert(reply({1,3,2,7,9}));
  assert(diagnosticValid[Diagnostics::OperationalDetail]);
  assert(diagnosticValid[Diagnostics::OperatingState] && operatingStateKnown);
  assert(state("alarm_reset/availability") == "ONLINE");
  queueBtCommand(Helper::READ_FIREPLACE_STOVE_STATUS, h.readFireplaceStoveStatus);
  assert(writeBtData()); assert(reply({1,0x83,2}));
  assert(!diagnosticValid[Diagnostics::OperationalDetail]);
  assert(!diagnosticValid[Diagnostics::OperatingState] && !operatingStateKnown);
  assert(state("alarm_reset/availability") == "OFFLINE");

  reset();
  mqtt("alarm_reset/set", "invalid"); assert(!alarmReset.busy());
  mqtt("alarm_reset/set", "PRESS");
  assert(writeBtData()); sent({1,3,2,0xe5,0,1});
  assert(reply({1,3,2,0,0}));
  assert(state("alarm_reset_result/state") == "No active alarm");
  assert(!writeBtData()); // No write at all on a non-alarm stove.
  assert(transport.writes.size() == 1);

  reset();
  mqtt("alarm_reset/set", "PRESS");
  assert(writeBtData()); assert(reply({1,3,2,7,0}));
  assert(writeBtData()); sent({1,3,3,0x1c,0,1});
  assert(reply({1,3,2,0x55,0xa0}));
  assert(writeBtData()); sent({1,0x10,3,0x1c,0,1,2,0x55,0xa2});
  assert(!reply({1,0x10,3,0x1c,0,2}));
  assert(alarmReset.busy());
  assert(reply({1,0x10,3,0x1c,0,1}));
  assert(state("alarm_reset_result/state") == "Pending");
  assert(writeBtData()); sent({1,3,2,0xe5,0,1});
  assert(reply({1,3,2,0,0}));
  assert(writeBtData()); sent({1,3,2,0xe6,0,1});
  assert(reply({1,3,2,0,0}));
  assert(state("alarm_reset_result/state") == "Alarm cleared");
  assert(state("alarm_code/state") == "0");
  assert(!writeBtData());
  assert(mqttClient.states.count("edilkamin/322707E4/hvac_mode/state") == 0);
  unsigned resetWrites = 0;
  for (const auto &write : transport.writes) if (write[1] == 0x10) ++resetWrites;
  assert(resetWrites == 1); // No implicit clear, pulse, retry or ignition.

  reset();
  mqtt("alarm_reset/set", "PRESS");
  assert(writeBtData()); assert(reply({1,3,2,7,0}));
  assert(writeBtData()); assert(reply({1,3,2,0,2}));
  assert(state("alarm_reset_result/state") == "Reset already set");
  assert(!writeBtData()); assert(transport.writes.size() == 2);

  reset();
  mqtt("alarm_reset/set", "PRESS");
  assert(writeBtData()); assert(reply({1,3,2,7,0}));
  assert(writeBtData()); assert(reply({1,3,2,0x55,0xa1}));
  assert(state("alarm_reset_result/state") == "Power command is on");
  assert(!writeBtData()); assert(transport.writes.size() == 2);

  reset();
  mqtt("alarm_reset/set", "PRESS");
  assert(writeBtData());
  handleBtFailure();
  assert(state("alarm_reset_result/state") == "Request failed");
  assert(!writeBtData());

  // Regression: publishSensorDiscovery must not mark later valid sensors OFFLINE on one failure.
  reset();
  publishSensor(SensorDiscovery::Alarm, "0");
  publishSensor(SensorDiscovery::StatusCode, "2/2");
  mqttClient.publishCalls = 0;
  mqttClient.failAtCall = 0; // Fail config publish of Alarm (index 0)
  publishSensorDiscovery();
  assert(sensorDiscoveryDirty);
  assert(state("status_code/availability") == "ONLINE");

  // Regression: preset_mode=Auto works before first READ_FAN; Man. Px and fan_mode trigger refresh.
  reset();
  fan1PowerValid = fan1PowerFresh = false;
  mqtt("preset_mode/set", "Auto");
  assert(writeBtData()); sent({1, 6, 5, 35, 1, 1});
  assert(reply({1, 6, 5, 35, 1, 1}));

  reset();
  fan1PowerValid = true;
  fan1PowerFresh = false;
  mqtt("preset_mode/set", "Man. P3");
  assert(fanRefreshStep == 0); // Refresh triggered instead of silently dropping command.
  assert(writeBtData()); sent({1, 3, 5, 72, 0, 1}); assert(reply({1, 3, 2, 0, 1}));
  assert(writeBtData()); sent({1, 3, 5, 43, 0, 1}); assert(reply({1, 3, 2, 0, 0}));
  assert(writeBtData()); sent({1, 3, 5, 41, 0, 1}); assert(reply({1, 3, 2, 4, 2}));
  assert(writeBtData()); sent({1, 6, 5, 35, 0, 1}); assert(reply({1, 6, 5, 35, 0, 1}));
  assert(writeBtData()); sent({1, 6, 5, 41, 4, 3}); assert(reply({1, 6, 5, 41, 4, 3}));
  assert(state("preset_mode/state") == "Man. P3");

  reset();
  fans.requireRefresh(); // Simulates READ_RELAX failure while fan1PowerFresh is still true.
  mqtt("fan_mode/set", "60%");
  assert(fanRefreshStep == 0);
  assert(writeBtData()); sent({1, 3, 5, 72, 0, 1}); assert(reply({1, 3, 2, 0, 1}));
  assert(writeBtData()); sent({1, 3, 5, 43, 0, 1}); assert(reply({1, 3, 2, 0, 0}));
  assert(writeBtData()); sent({1, 3, 5, 41, 0, 1}); assert(reply({1, 3, 2, 2, 4}));
  assert(writeBtData()); sent({1, 6, 5, 41, 3, 4}); assert(reply({1, 6, 5, 41, 3, 4}));
  assert(state("fan_mode/state") == "60%");

  // Regression: READ_FAN updates preset_mode too, and READ_AUTOMATIC=0 restores preset_mode.
  reset();
  for (size_t i = 0; i < queryQueueElements; ++i)
    assert(queryQueue[i].name != Helper::READ_POWER);
  automatic = false;
  queueBtCommand(Helper::READ_FAN, h.readFan);
  assert(writeBtData()); assert(reply({1, 3, 2, 5, 4}));
  assert(state("fan_mode/state") == "100%");
  assert(state("preset_mode/state") == "Man. P4");
  assert(mqttClient.retained["edilkamin/322707E4/preset_mode/state"]);
  queueBtCommand(Helper::READ_AUTOMATIC, h.readAutomatic);
  assert(writeBtData()); assert(reply({1, 3, 2, 1, 0}));
  assert(state("preset_mode/state") == "Auto");
  queueBtCommand(Helper::READ_AUTOMATIC, h.readAutomatic);
  assert(writeBtData()); assert(reply({1, 3, 2, 0, 0}));
  assert(state("preset_mode/state") == "Man. P4");

  // Regression: rapid target temperature updates coalesce in-place.
  reset();
  mqtt("target_temperature/set", "20.0");
  mqtt("target_temperature/set", "21.5");
  mqtt("target_temperature/set", "22.5");
  assert(writeBtData()); sent({1, 6, 5, 37, 0, 225});
  assert(reply({1, 6, 5, 37, 0, 225}));
  assert(!writeBtData());

  // Regression: manual bluetooth=OFF prevents automatic reconnect requests until ON.
  reset();
  mqtt("bluetooth/set", "OFF");
  assert(btManualOff && !doBtConnect);
  assert(state("bluetooth/state") == "OFF");
  mqtt("diagnostics/refresh", "PRESS");
  assert(!doBtConnect);
  mqtt("bluetooth/set", "ON");
  assert(!btManualOff && doBtConnect);

  // Regression: diagnostics pass deduplicates shared registers and derives P1..P5 from block read.
  reset();
  mqtt("diagnostics/refresh", "PRESS");
  unsigned fullReads = 0;
  while (writeBtData()) {
    ++fullReads;
    const byte count = transport.writes.back()[5];
    if (count == 8) {
      assert(reply({1,3,16,'A','B',0,0,0,0,0,0,0,0,0,0,0,0,0,0}));
    } else if (count == 5) {
      assert(reply({1,3,10, 0,10, 0,20, 0,30, 0,40, 0,50}));
    } else {
      assert(reply({1,3,2, 0,1}));
    }
  }
  assert(fullReads == 22); // Down from 30: no duplicate 02E4/E5/E6, P1..P5 from 0335x5.
  assert(state("working_hours_p1/state") == "10");
  assert(state("working_hours_p5/state") == "50");
  assert(state("working_hours_total/state") == "150");

  // Periodic diagnostics pass skips static Text fields and fresh polled status registers.
  transport.writes.clear();
  refreshDiagnostics(false);
  unsigned periodicReads = 0;
  while (writeBtData()) {
    ++periodicReads;
    const byte count = transport.writes.back()[5];
    assert(count != 8); // No static 8-register identity reads in periodic pass.
    if (count == 5) {
      assert(reply({1,3,10, 0,10, 0,20, 0,30, 0,40, 0,50}));
    } else {
      assert(reply({1,3,2, 0,1}));
    }
  }
  assert(periodicReads == 5);

  // Small MTU (< 51) falls back to individual P1..P5 reads instead of block read.
  reset();
  bleMtu = 36; // Fits 32-byte replies (32 + 3 = 35 <= 36), rejects 48-byte replies.
  refreshDiagnostics(false);
  unsigned smallMtuReads = 0;
  while (writeBtData()) {
    ++smallMtuReads;
    assert(transport.writes.back()[5] == 1);
    assert(reply({1,3,2, 0,7}));
  }
  assert(smallMtuReads == 12); // HW rev, DB code, 02E4/E5/E6 (once each), alarms, ignitions, P1..P5
  assert(state("working_hours_p1/state") == "7");
  assert(!diagnosticValid[Diagnostics::WorkingHoursTotal]);

  // Regression: clearRetainedCommandTopics clears stale retained commands with empty retained payload.
  reset();
  clearRetainedCommandTopics();
  assert(state("hvac_mode/set") == "" && mqttClient.retained["edilkamin/322707E4/hvac_mode/set"]);
  assert(state("relax/set") == "" && mqttClient.retained["edilkamin/322707E4/relax/set"]);
  assert(state("alarm_reset/set") == "" && mqttClient.retained["edilkamin/322707E4/alarm_reset/set"]);
  staticDiscoveryDirty = false;
  mqttCallback("homeassistant/status", reinterpret_cast<byte *>(const_cast<char *>("online")), 6);
  assert(staticDiscoveryDirty);
  publishStaticDiscovery();
  assert(!staticDiscoveryDirty);

  // Regression: fan-independent user writes run immediately ahead of fan bootstrap,
  // while fan-dependent writes still wait for bootstrap and preserve FIFO order.
  reset();
  fanRefreshStep = 0; // Fresh BLE wake-up from sleep.
  mqtt("relax/set", "ON");
  mqtt("target_temperature/set", "22.5");
  assert(writeBtData()); sent({1, 6, 5, 43, 1, 1});
  assert(reply({1, 6, 5, 43, 1, 1}));
  assert(state("relax/state") == "ON");
  assert(writeBtData()); sent({1, 6, 5, 37, 0, 225});
  assert(reply({1, 6, 5, 37, 0, 225}));
  assert(state("target_temperature/state") == "22.5");
  assert(writeBtData()); sent({1, 3, 5, 72, 0, 1}); // Bootstrap runs afterwards.
  assert(reply({1, 3, 2, 0, 1}));

  reset();
  fanRefreshStep = 0;
  fan1PowerFresh = false;
  mqtt("preset_mode/set", "Man. P2");
  mqtt("relax/set", "OFF"); // Must stay behind Man. P2 (strict FIFO).
  assert(writeBtData()); sent({1, 3, 5, 72, 0, 1}); assert(reply({1, 3, 2, 0, 1}));
  assert(writeBtData()); sent({1, 3, 5, 43, 0, 1}); assert(reply({1, 3, 2, 0, 0}));
  assert(writeBtData()); sent({1, 3, 5, 41, 0, 1}); assert(reply({1, 3, 2, 4, 1}));
  assert(writeBtData()); sent({1, 6, 5, 35, 0, 1}); assert(reply({1, 6, 5, 35, 0, 1}));
  assert(writeBtData()); sent({1, 6, 5, 41, 4, 2}); assert(reply({1, 6, 5, 41, 4, 2}));
  assert(writeBtData()); sent({1, 6, 5, 43, 0, 0}); assert(reply({1, 6, 5, 43, 0, 0}));
  assert(state("preset_mode/state") == "Man. P2" && state("relax/state") == "OFF");

  puts("Firmware MQTT / BLE flow tests passed (transport and AES mocked)");
}
