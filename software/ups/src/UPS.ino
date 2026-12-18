#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <BQ25798.h>
#include <PubSubClient.h>
#include <Syslog.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <Wire.h>
#include <arduino-timer.h>
#include <driver/gpio.h>
#include <esp_core_dump.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>

#include "board_config.h"
#include "boot_settings.h"
#include "charge_current.h"
#include "config.h"
#include "config_web_server.h"
#include "device_connection_state.h"
#include "firmware_update_esp32.h"
#include "firmware_update_mqtt.h"
#include "homeassistant_mqtt.h"
#include "input_detection.h"
#include "led_blinker.h"
#include "logger.h"
#include "mqtt_worker.h"
#include "recovery_commands.h"
#include "recovery_esp32.h"
#include "settings_apply.h"
#include "settings_nvs.h"
#include "settings_service.h"
#include "telemetry_policy.h"
#include "version.h"
#include "wifi_settings_esp32.h"

// Every adapter selects a constexpr hardware profile with explicit pin assignments.
static_assert(hardware.pins.I2C_SDA >= 0 && hardware.pins.I2C_SCL >= 0 && hardware.pins.I2C_SDA != hardware.pins.I2C_SCL,
              "Select distinct I2C pins in the hardware profile");
static_assert(hardware.pins.LED >= -1 && hardware.pins.LED != hardware.pins.I2C_SDA && hardware.pins.LED != hardware.pins.I2C_SCL,
              "Define a separate LED pin, or -1 for no LED");
static_assert(hardware.pins.CHARGE_ARM == -1 || (hardware.pins.CHARGE_ARM >= 0 && hardware.pins.CHARGE_ARM != hardware.pins.I2C_SDA &&
                                              hardware.pins.CHARGE_ARM != hardware.pins.I2C_SCL && hardware.pins.CHARGE_ARM != hardware.pins.LED),
              "Define a separate CHARGE_ARM pin, or -1 for no hardware charge control");

constexpr long ONE_SECOND_IN_MILLIS = 1000;
constexpr unsigned long WIFI_RECONNECT_INTERVAL_MILLIS = 30 * ONE_SECOND_IN_MILLIS;
constexpr unsigned long MQTT_RECONNECT_INTERVAL_MILLIS = 60 * ONE_SECOND_IN_MILLIS;
constexpr unsigned long CHARGER_RECONNECT_INTERVAL_MILLIS = 5 * ONE_SECOND_IN_MILLIS;
constexpr double ONE_VOLT_IN_MILLIVOLTS = 1000.0;
constexpr double ONE_AMP_IN_MILLIAMPS = 1000.0;
constexpr double ZERO_DEGC_IN_KELVINS = 273.15;

Logger logger(nullptr, &Serial);  // create a logger instance with Serial as the output stream
WiFiUDP udpClient;
MqttWorker mqttWorker;
BQ25798 bq25798 = BQ25798();
HomeAssistant::MQTT haClient(mqttWorker, logger);  // Identity is assigned only after saved settings load.
DeviceIdentity sessionIdentity;
char recoveryHostname[32] = {};
bool settingsReady = false;
Settings::NvsBackend settingsBackend;
Settings::Store settingsStore(settingsBackend, hardware);
Settings::Service configurationService(settingsStore, hardware, config);
Settings::NvsBackend wifiPendingBackend("wifi-pending");
Settings::Esp32WifiDriver wifiDriver;
Settings::WifiStore wifiSettings(wifiPendingBackend, wifiDriver);
ConfigWeb::Controller configurationWeb(configurationService, hardware, config, wifiSettings);
ConfigWeb::LanServer configurationServer(configurationWeb);
Settings::NvsBackend recoveryBackend("recovery-ap");
Recovery::Esp32Driver recoveryDriver;
Recovery::Manager recoveryManager(recoveryBackend, recoveryDriver);
Recovery::Commands recoveryCommands;
FirmwareUpdate::Esp32Backend firmwareBackend(hardware);
FirmwareUpdate::Service firmwareUpdates(firmwareBackend, FIRMWARE_VERSION);
bool firmwareWorkerReady = false;
bool pushOTAActive = false;
class FirmwareControls : public FirmwareUpdate::Control {
 public:
  FirmwareUpdate::Error validateInstall(const char* version) const override;
  FirmwareUpdate::Error requestInstall(const char* version) override;
  FirmwareUpdate::Error requestCheck() override;
  FirmwareUpdate::Error cancel() override;
};
FirmwareControls firmwareControls;
FirmwareUpdate::Mqtt firmwareMqtt(firmwareUpdates, firmwareControls, haClient);
bool deviceAvailabilityDirty = true;
bool otaReady = false;
bool networkWorkerReady = false;
DeviceNetwork::WifiRetry wifiRetry(WIFI_RECONNECT_INTERVAL_MILLIS);
DeviceNetwork::ConnectionState connectionState(MQTT_RECONNECT_INTERVAL_MILLIS);
uint32_t mqttSession = 0;
int discoveryIndex = -1;
Syslog* syslog = nullptr;
LEDBlinker ledBlinker(hardware.pins.LED, 3 * ONE_SECOND_IN_MILLIS, hardware.pins.LED_ACTIVE_HIGH);
Timer<10> timers;
Timer<>::Task backupRecoveryTask = nullptr;
bool chargerReady = false;
bool chargerHasConnected = false;
bool i2cReady = false;
bool chargerAvailabilityDirty = true;
int lastVBUS_STAT = -1;
InputDetection::Retry inputDetectionRetry;
PowerOverride::State powerOverrides;
bool overrideHizOwned = false;  // Clear only HiZ requested by this test, not a protection-triggered HiZ.
bool overrideChargeArmRevoked = false;

void setChargerReady(bool ready);
void setChargeArm(bool armed);
bool onetimeSetupIfNeeded(bool force, bool reset);
bool servicePowerOverrides(bool restoreChargeArm);
bool applyChargeProfile();

std::array<int, BQ25798::SETTINGS_COUNT> oldRawValue;
std::array<int, BQ25798::SETTINGS_COUNT> newRawValue;
std::array<HomeAssistant::EntityMultiConfig, BQ25798::SETTINGS_COUNT> haConfig;

HomeAssistant::EntityConfig haConfigUptime{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "uptime",
    .state_key = "uptime",
    .entity_category = "diagnostic",
    .device_class = "duration",
    .state_class = "measurement",
    .unit_of_measurement = "s",
    .name = "Uptime",
    .icon = "mdi:chart-box-outline",
    .independentOfCharger = true,
}};

HomeAssistant::EntityConfig haConfigBatteryType{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_type",
    .state_key = "battery_type",
    .entity_category = "diagnostic",
    .name = "Battery cell type",
    .icon = "mdi:battery",
    .independentOfCharger = true,
}};

HomeAssistant::EntityConfig haConfigBatteryCapacity{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_capacity",
    .state_key = "battery_capacity",
    .entity_category = "diagnostic",
    .unit_of_measurement = "mAh",
    .name = "Battery pack capacity",
    .icon = "mdi:battery",
    .independentOfCharger = true,
}};

HomeAssistant::EntityConfig haConfigBatteryAlmostDepletedVoltage{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_approx20_percent_capacity_under_max_load",
    .state_key = "battery_approx20_percent_capacity_under_max_load",
    .entity_category = "diagnostic",
    .device_class = "voltage",
    .unit_of_measurement = "mV",
    .name = "Battery cell 20% voltage under max load",
    .icon = "mdi:battery-low",
    .independentOfCharger = true,
}};

HomeAssistant::EntityConfig haConfigBatteryApprox80Voltage{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_cell_approx80_percent_capacity",
    .state_key = "battery_cell_approx80_percent_capacity",
    .entity_category = "diagnostic",
    .device_class = "voltage",
    .unit_of_measurement = "mV",
    .name = "Battery cell 80% voltage",
    .icon = "mdi:battery-80",
    .independentOfCharger = true,
}};

HomeAssistant::EntityConfig haConfigBatteryAlmostDepleted{HomeAssistant::EntityBaseConfig{
    .component = "binary_sensor",
    .config_key = "battery_almost_depleted",
    .state_key = "battery_almost_depleted",
    // .entity_category = "diagnostic",
    .device_class = "battery",
    .name = "Battery pack discharge state",
}};

HomeAssistant::EntityConfig haConfigChargeInhibit{HomeAssistant::EntityBaseConfig{
    .component = "switch",
    .config_key = "charge_inhibit",
    .state_key = "charge_inhibit",
    .entity_category = "config",
    .name = "Inhibit charging",
    .icon = "mdi:battery-off-outline",
}};

HomeAssistant::EntityConfig haConfigBatterySupply{HomeAssistant::EntityBaseConfig{
    .component = "switch",
    .config_key = "force_battery_supply",
    .state_key = "force_battery_supply",
    .entity_category = "config",
    .name = "Force battery supply",
    .icon = "mdi:battery-arrow-down",
}};

HomeAssistant::EntityConfig haConfigBatteryCellCount{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_cell_count",
    .state_key = "battery_cell_count",
    .entity_category = "diagnostic",
    .device_class = "",
    .state_class = "measurement",
    .unit_of_measurement = "",
    .name = "Battery pack cell count",
    .icon = "mdi:battery-unknown",
}};

HomeAssistant::EntityConfig haConfigChargeProfile{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "charge_profile",
    .state_key = "charge_profile",
    .entity_category = "diagnostic",
    .name = "Charge profile",
    .icon = "mdi:battery-charging",
}};

HomeAssistant::EntityConfig haConfigChargeVoltage{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "charge_voltage_limit",
    .state_key = "charge_voltage_limit",
    .entity_category = "diagnostic",
    .device_class = "voltage",
    .unit_of_measurement = "V",
    .name = "Battery pack charge voltage limit",
    .icon = "mdi:battery-charging",
}};

HomeAssistant::EntityConfig haConfigBatteryTemperature{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_temperature",
    .state_key = "battery_temperature",
    .entity_category = "diagnostic",
    .device_class = "temperature",
    .state_class = "measurement",
    .unit_of_measurement = "°C",
    .name = "Battery pack temperature",
    .icon = "mdi:thermometer",
}};
HomeAssistant::EntityConfig haConfigBatteryPercent{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "battery_percent",
    .state_key = "battery_percent",
    .entity_category = "diagnostic",
    .device_class = "battery",
    .state_class = "measurement",
    .unit_of_measurement = "%",
    .name = "Battery pack percent",
    .icon = "",
}};
HomeAssistant::EntityConfig haConfigPBAT{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "PBAT",
    .state_key = "PBAT",
    .entity_category = "diagnostic",
    .device_class = "power",
    .state_class = "measurement",
    .unit_of_measurement = "W",
    .name = "Battery pack power",
    .icon = "",
}};
HomeAssistant::EntityConfig haConfigPBUS{HomeAssistant::EntityBaseConfig{
    .component = "sensor",
    .config_key = "PBUS",
    .state_key = "PBUS",
    .entity_category = "diagnostic",
    .device_class = "power",
    .state_class = "measurement",
    .unit_of_measurement = "W",
    .name = "",
    .icon = "",
}};
HomeAssistant::EntityConfig haConfigResetButton{HomeAssistant::EntityBaseConfig{
    .component = "button",
    .config_key = "reset_button",
    .state_key = "reset_button",
    .entity_category = "config",
    .device_class = "",
    .state_class = "",
    .unit_of_measurement = "",
    .name = "Reset BQ25798",
    .icon = "mdi:restart",
}};

HomeAssistant::EntityConfig haConfigReconfigureButton{HomeAssistant::EntityBaseConfig{
    .component = "button",
    .config_key = "reconfigure_button",
    .state_key = "reconfigure_button",
    .entity_category = "config",
    .device_class = "",
    .state_class = "",
    .unit_of_measurement = "",
    .name = "Reconfigure BQ25798",
    .icon = "mdi:reload",
}};

const char* fix_unit(const char* unit) {
  if (unit && std::strcmp(unit, "degC") == 0) {
    return "°C";
  }
  return unit;
}

void patWatchdog() {
  // To keep the device in host mode, the host has  to reset the watchdog timer
  // by writing 1 to WD_RST bit before the watchdog timer expires
  bq25798.setWD_RST(true);  // reset the watchdog timer
}

bool checkForError() {
  if (bq25798.lastError()) {
    logger.log(LOG_ERR, "Error: %d\n", bq25798.lastError());
    bq25798.clearError();
    setChargerReady(false);
    return true;
  }
  return false;
}

int batteryCellCount() {
  switch (bq25798.getCELL()) {
    case BQ25798::CELL_t::CELL_1S:
      return 1;
      break;
    case BQ25798::CELL_t::CELL_2S:
      return 2;
      break;
    case BQ25798::CELL_t::CELL_3S:
      return 3;
      break;
    case BQ25798::CELL_t::CELL_4S:
      return 4;
      break;
    default:
      logger.log(LOG_ERR, "Unknown battery cell count: %d", bq25798.getCELL());
      return 0;
  }
}

bool firstRun = true;  // flag to indicate if this is the first run of the loop
void trackChanges() {
  for (int i = 0; i < BQ25798::SETTINGS_COUNT; i++) {
    const auto& setting = bq25798.getSetting(i);
    newRawValue[i] = bq25798.getRaw(setting);
    if (checkForError()) {
      logger.log(LOG_ERR, "Error reading setting %d (%s)\n", i, setting.name);
      return;  // stop tracking changes if there is an error
    }
  }

  if (firstRun) {
    for (int i = 0; i < BQ25798::SETTINGS_COUNT; i++) {
      oldRawValue[i] = newRawValue[i];
    }
  }

  // every next time check if the values changed
  for (int i = 0; i < BQ25798::SETTINGS_COUNT; i++) {
    const auto& setting = bq25798.getSetting(i);

    if (setting.is_flag && haConfig[i].configBinarySensor == nullptr) {
      continue;  // Read-cleared flags are exposed only by debug discovery.
    }

    if (setting.type == BQ25798::settings_type_t::BOOL) {
      // Debug also exposes read-cleared flags as sampled values, including their return to OFF.
      bool old_val = bq25798.rawToBool(oldRawValue[i], setting);
      bool new_val = bq25798.rawToBool(newRawValue[i], setting);
      haClient.publishStateIfNeeded(haConfig[i].configBinarySensor, new_val ? "ON" : "OFF", firstRun || oldRawValue[i] != newRawValue[i]);

      if (oldRawValue[i] != newRawValue[i]) {
        logger.log(LOG_INFO, "%s changed to %s (from %s)", setting.name, new_val ? "ON" : "OFF", old_val ? "ON" : "OFF");
      }

    } else if (setting.type == BQ25798::settings_type_t::ENUM) {
      const char* old_val_string = bq25798.rawToString(oldRawValue[i], setting);
      const char* new_val_string = bq25798.rawToString(newRawValue[i], setting);
      int old_val_int = bq25798.rawToInt(oldRawValue[i], setting);
      int new_val_int = bq25798.rawToInt(newRawValue[i], setting);

      haClient.publishStateIfNeeded(haConfig[i].configEnum, new_val_string, firstRun || oldRawValue[i] != newRawValue[i]);
      haClient.publishStateIfNeeded(haConfig[i].configSensor, String(new_val_int), firstRun || oldRawValue[i] != newRawValue[i]);
      haClient.publishStateIfNeeded(haConfig[i].configBinarySensor, String(new_val_int ? "ON" : "OFF"), firstRun || oldRawValue[i] != newRawValue[i]);

      if (oldRawValue[i] != newRawValue[i]) {
        logger.log(LOG_INFO, "%s changed to \"%s\" (%d), was \"%s\" (%d)", setting.name, new_val_string, new_val_int, old_val_string, old_val_int);
      }

    } else if (setting.type == BQ25798::settings_type_t::INT) {
      int new_val = bq25798.rawToInt(newRawValue[i], setting);
      haClient.publishStateIfNeeded(haConfig[i].configSensor, String(new_val));

    } else if (setting.type == BQ25798::settings_type_t::FLOAT) {
      float new_val = bq25798.rawToFloat(newRawValue[i], setting);
      haClient.publishStateIfNeeded(haConfig[i].configSensor, String(new_val));
    }
  }

  // update the old values
  for (int i = 0; i < BQ25798::SETTINGS_COUNT; i++) {
    oldRawValue[i] = newRawValue[i];
  }
  firstRun = false;
}

void sendCalculatedValues() {
  haClient.publishStateIfNeeded(&haConfigChargeProfile, ChargeControl::name(config.power.charger.chargeProfile.mode));
  haClient.publishStateIfNeeded(&haConfigChargeVoltage, String(bq25798.getVREG() / ONE_VOLT_IN_MILLIVOLTS, 2));
  // Send calculated values
  double ts_adc = bq25798.getTS_ADC() / 100.0;  // convert from percent to 0.0-1.0 range
  double ts_combo_resistance = ts_adc * Hardware::kTsRegnResistanceOhm / (1.0 - ts_adc);
  double ts_resistance = 1.0 / (1.0 / ts_combo_resistance - 1.0 / Hardware::kTsGroundResistanceOhm);
  double ts_temperature =
      1.0 / (1.0 / (ZERO_DEGC_IN_KELVINS + 25.0) + log(ts_resistance / config.temperatureSensor.resistance_25degC) / config.temperatureSensor.beta) -
      ZERO_DEGC_IN_KELVINS;
  if (ts_adc > 0 && ts_adc < 1 && ts_resistance > 0 && std::isfinite(ts_temperature)) {
    haClient.publishStateIfNeeded(&haConfigBatteryTemperature, String(ts_temperature, 1));
  }

  const int cells = batteryCellCount();
  const int vbat_mV = bq25798.getVBAT_ADC();
  const bool validBatterySample = bq25798.getADC_EN() && bq25798.getADC_RATE() == BQ25798::ADC_RATE_t::ADC_RATE_CONTINUOUS &&
                                  !bq25798.getVBAT_ADC_DIS() &&
                                  bq25798.getVBAT_PRESENT_STAT() == BQ25798::VBAT_PRESENT_STAT_t::VBAT_PRESENT_STAT_PRESENT && vbat_mV > 0;
  if (checkForError()) {
    return;
  }
  const int depletedCell_mV = config.battery.cell.approx20PercentCapacityUnderMaxLoad_mV;
  const char* depletedState = "None";  // HA MQTT binary sensor unknown state.
  if (depletedCell_mV > 0 && cells > 0 && validBatterySample) {
    depletedState = vbat_mV / static_cast<double>(cells) <= depletedCell_mV ? "ON" : "OFF";
  }
  haClient.publishStateIfNeeded(&haConfigBatteryAlmostDepleted, depletedState);

  if (cells > 0 && bq25798.getVBAT_ADC() > 0 && config.power.charger.maxCellVoltage_mV > config.power.charger.minCellVoltage_mV) {
    double vbat_percent = 100 * (bq25798.getVBAT_ADC() / cells - config.power.charger.minCellVoltage_mV) /
                          (config.power.charger.maxCellVoltage_mV - config.power.charger.minCellVoltage_mV);
    vbat_percent = constrain(vbat_percent, 0.0, 100.0);
    haClient.publishStateIfNeeded(&haConfigBatteryPercent, String(vbat_percent, 0));
  }

  double bat_power = (bq25798.getIBAT_ADC() / ONE_AMP_IN_MILLIAMPS) * (bq25798.getVBAT_ADC() / ONE_VOLT_IN_MILLIVOLTS);
  haClient.publishStateIfNeeded(&haConfigPBAT, String(bat_power), firstRun);

  double bus_power = (bq25798.getIBUS_ADC() / ONE_AMP_IN_MILLIAMPS) * (bq25798.getVBUS_ADC() / ONE_VOLT_IN_MILLIVOLTS);
  haClient.publishStateIfNeeded(&haConfigPBUS, String(bus_power), firstRun);

  if (cells > 0) {
    haClient.publishStateIfNeeded(&haConfigBatteryCellCount, String(cells), firstRun);
  }
}

bool applyBatteryChargeCurrent() {
  const char* error = ChargeControl::applyCurrentLimit(config.power.charger.ICHG_mA, config.battery.pack.maxChargeCurrent_mA, bq25798);
  if (error) {
    setChargerReady(false);  // Also revoke V4 CHARGE_ARM on a failed write/readback.
    logger.log(LOG_ERR, "Battery %s: %s", config.battery.cell.name.c_str(), error);
    return false;
  }
  return true;
}

bool validOverrideBatterySample() {
  return bq25798.getADC_EN() && bq25798.getADC_RATE() == BQ25798::ADC_RATE_t::ADC_RATE_CONTINUOUS && !bq25798.getVBAT_ADC_DIS() &&
         bq25798.getVBAT_PRESENT_STAT() == BQ25798::VBAT_PRESENT_STAT_t::VBAT_PRESENT_STAT_PRESENT && bq25798.getVBAT_ADC() > 0;
}

void publishPowerOverrideStates(bool force = false) {
  haClient.publishStateIfNeeded(&haConfigChargeInhibit, powerOverrides.chargeInhibit ? "ON" : "OFF", force);
  if (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED) {
    haClient.publishStateIfNeeded(&haConfigBatterySupply, powerOverrides.batterySupply ? "ON" : "OFF", force);
  }
}

bool applyChargeInhibit() {
  if (!powerOverrides.inhibitsCharging()) return true;
  setChargeArm(false);
  overrideChargeArmRevoked = hardware.pins.CHARGE_ARM >= 0;
  if (bq25798.getEN_CHG()) {
    bq25798.setEN_CHG(false);
    if (checkForError()) return false;
    bq25798.readAllRegisters();
    if (checkForError()) return false;
    if (bq25798.getEN_CHG()) {
      logger.log(LOG_ERR, "Cannot verify diagnostic charge inhibit.");
      setChargerReady(false);
      return false;
    }
  }
  return true;
}

// Called only after a successful register refresh. HiZ changes and ADC recovery
// follow BQ25798 SLUSDV2C rev. C, sections 7.3.6.5 and 7.5.1.42.
bool servicePowerOverrides(bool restoreChargeArm) {
  if (powerOverrides.cancelIfLow(config.battery.cell.overrideLimits, bq25798.getVBAT_ADC(), batteryCellCount(), validOverrideBatterySample())) {
    logger.log(LOG_WARNING, "Diagnostic overrides cancelled: low battery or invalid battery measurement (VBAT=%d mV).", bq25798.getVBAT_ADC());
  }
  if (!applyChargeInhibit()) return false;

  if (powerOverrides.batterySupply || overrideHizOwned) {
    const bool desiredHiz = powerOverrides.batterySupply;
    if (desiredHiz) overrideHizOwned = true;  // Preserve cleanup even if the write/read fails.
    bool changed = false;
    if (bq25798.getEN_HIZ() != desiredHiz) {
      bq25798.setEN_HIZ(desiredHiz);
      if (checkForError()) return false;
      bq25798.readAllRegisters();  // Entering HiZ clears ADC_EN in the hardware.
      if (checkForError()) return false;
      changed = true;
      inputDetectionRetry.resetInput();
    }
    // Keep voltage/current measurements running in HiZ and after an interrupted entry.
    if (!bq25798.getADC_EN()) {
      bq25798.setADC_EN(true);
      if (checkForError()) return false;
      changed = true;
    }
    if (changed) {
      bq25798.readAllRegisters();
      if (checkForError()) return false;
    }
    if (bq25798.getEN_HIZ() != desiredHiz || !bq25798.getADC_EN()) {
      logger.log(LOG_ERR, "Cannot verify diagnostic HiZ/ADC state.");
      setChargerReady(false);
      return false;
    }
    if (!desiredHiz) overrideHizOwned = false;
  }

  if (restoreChargeArm && overrideChargeArmRevoked && !configurationService.powerPending() && !powerOverrides.inhibitsCharging()) {
    return onetimeSetupIfNeeded(false, false);  // Revalidate before restoring physical charge permission.
  }
  return true;
}

bool requestPowerOverride(PowerOverride::Kind kind, bool enabled) {
  if (enabled) {
    if (!chargerReady) return false;
    bq25798.readAllRegisters();
    if (checkForError()) return false;
    if (!powerOverrides.canStart(config.battery.cell.overrideLimits, bq25798.getVBAT_ADC(), batteryCellCount(), validOverrideBatterySample())) {
      logger.log(LOG_WARNING, "Diagnostic override rejected: require valid battery measurement >= %d mV/cell (pack average).",
                 config.battery.cell.overrideLimits.startCell_mV);
      return false;
    }
    if (kind == PowerOverride::Kind::BATTERY_SUPPLY &&
        (hardware.powerPath() != Hardware::PowerPath::VSYS_UNINTERRUPTED || (bq25798.getEN_HIZ() && !overrideHizOwned))) {
      logger.log(LOG_WARNING, "Battery-supply test requires SYS mode and no existing protection HiZ.");
      return false;
    }
  }
  powerOverrides.set(kind, enabled);
  if (!chargerReady) return !enabled;  // OFF always cancels the request; hardware cleanup waits for I2C recovery.
  if (!servicePowerOverrides(true) || !applyChargeProfile()) return false;
  logger.log(LOG_INFO, "Diagnostic overrides: charge inhibit=%d, battery supply=%d.", powerOverrides.chargeInhibit, powerOverrides.batterySupply);
  return true;
}

void checkChargerStatus() {
  if (configurationService.powerPending()) return;
  if (powerOverrides.inhibitsCharging()) return;
  // Managed profiles use native VREG termination/recharge, never the legacy thresholds.
  if (config.power.charger.chargeProfile.mode != ChargeControl::Mode::LEGACY) {
    return;
  }
  if (!applyBatteryChargeCurrent()) return;
  // Enable the charger if everything is normal
  if (bq25798.getPG_STAT() == BQ25798::PG_STAT_t::PG_STAT_GOOD  //
      && bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE) {
    const int cells = batteryCellCount();
    if (cells <= 0) return;
    int cell_mV = bq25798.getVBAT_ADC() / cells;
    if (cell_mV > config.power.charger.vbatChgDisableIfCellAbove_mV &&  //
        (bq25798.getCHG_STAT() == BQ25798::CHG_STAT_t::CHG_STAT_NOT_CHARGING || bq25798.getCHG_STAT() == BQ25798::CHG_STAT_t::CHG_STAT_TERMINATED)) {
      if (bq25798.getEN_CHG() == true) {
        logger.log(LOG_INFO,
                   "Disabling charger, power is good, charger is not charging and battery cell (%d) is "
                   "above limit (%d) ...",
                   cell_mV, config.power.charger.vbatChgDisableIfCellAbove_mV);
        bq25798.setEN_CHG(false);  // disable the charger
      }
    } else if (cell_mV < config.power.charger.vbatChgEnableIfCellBelow_mV) {
      if (bq25798.getEN_CHG() == false) {
        logger.log(LOG_INFO,
                   "Enabling charger, power is good and battery cell (%d mV) is "
                   "below limit (%d mV)...",
                   cell_mV, config.power.charger.vbatChgEnableIfCellBelow_mV);
        bq25798.setEN_CHG(true);  // enable the charger
        if (hardware.pins.CHARGE_ARM >= 0 && !onetimeSetupIfNeeded(false, false)) setChargerReady(false);
      }
    }
  }
}

bool applyChargeProfile() {
  if (!applyBatteryChargeCurrent()) return false;
  if (!applyChargeInhibit()) return false;
  const auto& profile = config.power.charger.chargeProfile;
  if (profile.mode == ChargeControl::Mode::LEGACY) return true;
  const char* error = nullptr;
  if (bq25798.getPN() != BQ25798::PN_t::PN_BQ25798) {
    bq25798.setEN_CHG(false);
    error = "Managed charge profiles require a verified BQ25798";
  } else {
    const bool forwardPower = !configurationService.powerPending() && !powerOverrides.inhibitsCharging() &&
                              bq25798.getPG_STAT() == BQ25798::PG_STAT_t::PG_STAT_GOOD &&
                              bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE &&
                              bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_OTG_MODE;
    error = ChargeControl::apply(profile, batteryCellCount(), config.battery.cell.approx80PercentCapacity_mV, bq25798, forwardPower);
  }
  if (error) {
    logger.log(LOG_ERR, "Charge profile: %s", error);
    setChargerReady(false);
    return false;
  }
  return true;
}

void setChargeArm(bool armed) {
  if (hardware.pins.CHARGE_ARM >= 0) {
    digitalWrite(hardware.pins.CHARGE_ARM,
                 settingsReady && !configurationService.powerPending() && config.battery.pack.maxChargeCurrent_mA > 0 &&
                         armed && !powerOverrides.inhibitsCharging() ? HIGH : LOW);
  }
}

void setupChargeArm() {
  if (hardware.pins.CHARGE_ARM >= 0) {
    // Arduino digitalWrite requires pinMode first; preload the latch directly to avoid an initial HIGH pulse.
    gpio_set_level(static_cast<gpio_num_t>(hardware.pins.CHARGE_ARM), LOW);
    pinMode(hardware.pins.CHARGE_ARM, OUTPUT);
  }
}

bool configureChargerIfNeeded(bool force, bool reset) {
  if (configurationService.powerPending()) {
    bq25798.setEN_CHG(false);
    if (checkForError()) return false;
  }
  if (ChargeControl::currentLimit_mA(config.power.charger.ICHG_mA, config.battery.pack.maxChargeCurrent_mA) == 0) {
    return applyBatteryChargeCurrent();  // Reject an invalid/missing battery limit before resetting registers.
  }
  const auto& profile = config.power.charger.chargeProfile;
  if (profile.mode != ChargeControl::Mode::LEGACY &&
      (ChargeControl::plan(profile, batteryCellCount(), config.battery.cell.approx80PercentCapacity_mV).error ||
       bq25798.getPN() != BQ25798::PN_t::PN_BQ25798)) {
    return applyChargeProfile();  // Reject invalid configuration before a register reset.
  }
  if (bq25798.getVAC2_ADC_DIS() && !force) {
    // VAC2_ADC_DIS is false by default, so if it is true, it means the IC has already been initialized by us
    logger.log(LOG_INFO, "IC already initialized (VAC2_ADC_DIS == true), skipping configuration.");
    return applyChargeProfile();  // The old marker must not skip a changed voltage profile.
  }

  if (reset) {
    configurationService.invalidatePower();
    logger.log(LOG_INFO, "Resetting the IC completely...");
    bq25798.setREG_RST(true);  // reset the IC
    const unsigned long resetStarted = millis();
    while (bq25798.getREG_RST()) {
      ledBlinker.loop();
      if (!firmwareUpdates.reserved()) ArduinoOTA.handle();
      delay(10);
      bq25798.readAllRegisters();
      if (checkForError() || millis() - resetStarted >= 5000) {
        logger.log(LOG_ERR, "Charger reset failed or timed out; continuing service operation.");
        return false;
      }
    }
    logger.log(LOG_INFO, "Reset successful.");
  }

  logger.log(LOG_INFO, "Configuring BQ25798...");
  if (configurationService.powerPending()) {
    bq25798.setEN_CHG(false);
    if (checkForError()) return false;
  }
  if (!applyBatteryChargeCurrent()) return false;
  if (profile.mode != ChargeControl::Mode::LEGACY) {
    bq25798.setEN_CHG(false);
    if (checkForError()) return false;
  }
  // FIXME to prevent chip reset when the host controller is disconnected
  // temporarily
  bq25798.setWATCHDOG(BQ25798::WATCHDOG_t::WATCHDOG_DISABLE);  // disable watchdog timer

  // enable continuous ADC readout
  bq25798.setADC_RATE(BQ25798::ADC_RATE_t::ADC_RATE_CONTINUOUS);
  bq25798.setADC_SAMPLE(BQ25798::ADC_SAMPLE_t::ADC_SAMPLE_15BIT);
  bq25798.setADC_EN(true);  // trigger ADC one-shot mode

  bq25798.setIBUS_ADC_DIS(false);  // enable IBUS ADC
  bq25798.setIBAT_ADC_DIS(false);  // enable IBAT ADC
  bq25798.setEN_IBAT(true);        // enable IBAT measurement ("Enable the IBAT discharge sensing at battery or OTG condition")
  bq25798.setVAC2_ADC_DIS(true);   // disable VAC2 ADC (not used)

  // Preserve an active diagnostic HiZ request during explicit reconfiguration.
  bq25798.setEN_HIZ(powerOverrides.batterySupply);
  if (powerOverrides.batterySupply) {
    bq25798.readAllRegisters();
    if (checkForError()) return false;
    bq25798.setADC_EN(true);  // HiZ entry cleared it, including after an explicit BQ reset.
    if (checkForError()) return false;
    bq25798.readAllRegisters();
    if (checkForError()) return false;
    if (!bq25798.getADC_EN() || !bq25798.getEN_HIZ()) {
      logger.log(LOG_ERR, "Cannot preserve diagnostic HiZ/ADC during reconfiguration.");
      setChargerReady(false);
      return false;
    }
  }

  // Disable input type detection:
  bq25798.setAUTO_INDET_EN(false);

  if (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED) {
    // Set VSYS backup mode
    logger.log(LOG_INFO, "Using VSYS uninterrupted backup mode.");
    // bq25798.setVSYSMIN(config.VSYSMIN_mV);
    // bq25798.setVOTG(2800);  // minimum allowed value
    // bq25798.setIOTG(160);   // minimum allowed value
    // bq25798.setVBUS_BACKUP(BQ25798::VBUS_BACKUP_t::PCT_VBUS_BACKUP_100);
  } else {
    // Set PMID with switchover backup mode
    logger.log(LOG_INFO, "Using PMID with switchover backup mode.");
    if (config.power.output.VOTG_mV > 0) {
      bq25798.setVOTG(config.power.output.VOTG_mV);
    }
    if (config.power.output.IOTG_mA > 0) {
      bq25798.setIOTG(config.power.output.IOTG_mA);
    }
    bq25798.setVBUS_BACKUP(config.power.input.VBUSBackupPercentage);
  }

  if (config.power.input.VINDPM_mV > 0) {
    bq25798.setVINDPM(config.power.input.VINDPM_mV);
  }
  if (config.power.input.IINDPM_mA > 0) {
    bq25798.setIINDPM(config.power.input.IINDPM_mA);
  }

  // Enable BACKUP mode as needed:
  if (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED) {
    bq25798.setEN_BACKUP(false);
  } else {
    bq25798.setEN_BACKUP(true);
  }

  logger.log(LOG_INFO, "Configuration complete.");
  if (checkForError()) return false;
  if (profile.mode != ChargeControl::Mode::LEGACY) {
    bq25798.readAllRegisters();
    if (checkForError()) return false;
  }
  return applyChargeProfile();
}

bool onetimeSetupIfNeeded(bool force = false, bool reset = false) {
  setChargeArm(false);  // Also inhibit before an explicit reset or reconfiguration.
  inputDetectionRetry.resetInput();
  // An ESP32-only restart loses RAM requests while the BQ can retain HiZ and
  // the initialization marker. Restore the configured SYS input mode once at boot.
  if (!chargerHasConnected && !powerOverrides.inhibitsCharging() && hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED &&
      bq25798.getEN_HIZ()) {
    bq25798.setEN_HIZ(false);
    if (checkForError()) return false;
    bq25798.setADC_EN(true);
    if (checkForError()) return false;
    bq25798.readAllRegisters();
    if (checkForError()) return false;
    if (bq25798.getEN_HIZ() || !bq25798.getADC_EN()) {
      logger.log(LOG_ERR, "Cannot restore SYS input/ADC state after ESP32 startup.");
      return false;
    }
    logger.log(LOG_INFO, "Restored normal SYS input mode after ESP32 startup.");
  }
  if (!servicePowerOverrides(false)) return false;
  if (!configureChargerIfNeeded(force, reset)) return false;
  if (hardware.pins.CHARGE_ARM < 0) return true;  // Preserve older hardware behavior.

  // VAC2_ADC_DIS still skips the one-time configuration. These final charge
  // parameters must be established even when that marker was already set.
  const int chargeCurrent_mA = ChargeControl::currentLimit_mA(config.power.charger.ICHG_mA, config.battery.pack.maxChargeCurrent_mA);
  if (bq25798.getWATCHDOG() != BQ25798::WATCHDOG_t::WATCHDOG_DISABLE) {
    bq25798.setWATCHDOG(BQ25798::WATCHDOG_t::WATCHDOG_DISABLE);
    if (checkForError()) return false;
  }
  const int cells = batteryCellCount();
  const auto& profile = config.power.charger.chargeProfile;
  const auto desired = ChargeControl::plan(profile, cells, config.battery.cell.approx80PercentCapacity_mV);
  if (desired.error) return false;
  const auto configurationMatches = [&]() {
    return bq25798.getICHG() == chargeCurrent_mA && bq25798.getIPRECHG() <= config.battery.pack.maxChargeCurrent_mA &&
           bq25798.getWATCHDOG() == BQ25798::WATCHDOG_t::WATCHDOG_DISABLE && batteryCellCount() == cells &&
           (profile.mode == ChargeControl::Mode::LEGACY ||
            (bq25798.getVREG() == desired.pack_mV && (profile.rechargeOffset_mV == 0 || bq25798.getVRECHG() == profile.rechargeOffset_mV)));
  };

  // Read actual registers, not just the library's cached values after setters.
  bq25798.readAllRegisters();
  if (checkForError()) return false;
  if (!configurationMatches()) {
    logger.log(LOG_ERR, "Charge configuration readback mismatch; CHARGE_ARM remains LOW.");
    return false;
  }
  const bool enableCharge = !configurationService.powerPending() && !powerOverrides.inhibitsCharging();
  bq25798.setEN_CHG(enableCharge);
  if (checkForError()) return false;
  bq25798.readAllRegisters();
  if (checkForError()) return false;
  if (bq25798.getEN_CHG() != enableCharge || !configurationMatches()) {
    logger.log(LOG_ERR, "Charge enable/configuration readback mismatch; CHARGE_ARM remains LOW.");
    return false;
  }
  setChargeArm(enableCharge);  // Final action: CE_N may now go LOW and allow charging.
  overrideChargeArmRevoked = !enableCharge;
  return true;
}

void setChargerReady(bool ready) {
  if (!ready && chargerReady && config.battery.pack.maxChargeCurrent_mA > 0) configurationService.invalidatePower();
  if (!ready) {
    setChargeArm(false);     // Revoke even if readiness was already false.
    powerOverrides.clear();  // Never keep a test active without trustworthy measurements.
    inputDetectionRetry.resetInput();
  }
  if (chargerReady == ready) {
    return;
  }
  chargerReady = ready;
  chargerAvailabilityDirty = true;
  firstRun = true;
  if (!ready) {
    if (backupRecoveryTask != nullptr) {
      timers.cancel(backupRecoveryTask);
      backupRecoveryTask = nullptr;
    }
    ledBlinker.setSpeed(3 * ONE_SECOND_IN_MILLIS);
    logger.log(LOG_WARNING, "Charger unavailable; USB, network and OTA service remain active.");
  } else {
    lastVBUS_STAT = -1;
  }
}

bool serviceInputDetection() {
  if (powerOverrides.batterySupply || overrideHizOwned || bq25798.getEN_HIZ()) return true;
  if (!config.power.input.retryUnqualifiedAdapter) return true;

  // Called after a successful register refresh. Use VAC1 to identify the real
  // adapter: VBUS can remain present while the charger is running from battery.
  const auto vbus = bq25798.getVBUS_STAT();
  const bool present = bq25798.getAC1_PRESENT_STAT() == BQ25798::AC1_PRESENT_STAT_t::AC1_PRESENT_STAT_PRESENT;
  const bool powerGood = bq25798.getPG_STAT() == BQ25798::PG_STAT_t::PG_STAT_GOOD;
  const bool forwardMode = vbus != BQ25798::VBUS_STAT_t::VBUS_STAT_OTG_MODE && vbus != BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE;
  const bool busy = bq25798.getFORCE_INDET() || bq25798.getDPDM_STAT() == BQ25798::DPDM_STAT_t::DPDM_STAT_IN_PROGRESS;
  const auto action =
      inputDetectionRetry.update(millis(), present, powerGood, forwardMode, vbus == BQ25798::VBUS_STAT_t::VBUS_STAT_NOT_QUALIFIED_ADAPTOR, busy);
  if (action == InputDetection::Action::START) {
    logger.log(LOG_INFO, "Adapter remains unqualified after input settling; starting FORCE_INDET.");
    bq25798.setFORCE_INDET(true);
    return !checkForError();
  }
  if (action == InputDetection::Action::RESTORE_LIMIT) {
    const int detectedLimit = bq25798.getIINDPM();
    if (config.power.input.IINDPM_mA > 0) {
      bq25798.setIINDPM(config.power.input.IINDPM_mA);
      if (checkForError()) return false;
      bq25798.readAllRegisters();
      if (checkForError()) return false;
    }
    // Keep EN_EXTILIM unchanged: hardware may clamp the requested limit lower.
    logger.log(LOG_INFO, "Input detection finished: VBUS_STAT=%d; IINDPM detected=%d, configured=%d, readback=%d mA (hardware ILIM preserved).",
               static_cast<int>(bq25798.getVBUS_STAT()), detectedLimit, config.power.input.IINDPM_mA, bq25798.getIINDPM());
    inputDetectionRetry.limitRestored();
  }
  return true;
}

void serviceUnconfiguredCharger() {
  // V4 stays physically inhibited; legacy EN_CHG control is best effort after I2C becomes available.
  setChargeArm(false);
  static bool attempted = false;
  static unsigned long lastAttempt = 0;
  const unsigned long now = millis();
  if (attempted && now - lastAttempt < CHARGER_RECONNECT_INTERVAL_MILLIS) return;
  attempted = true;
  lastAttempt = now;
  if (!i2cReady) i2cReady = Wire.begin(hardware.pins.I2C_SDA, hardware.pins.I2C_SCL);
  if (!i2cReady) return;
  bq25798.clearError();
  if (bq25798.begin()) {
    bq25798.setEN_CHG(false);
    if (!bq25798.lastError()) bq25798.readAllRegisters();
    if (bq25798.lastError()) {
      logger.log(LOG_ERR, "Cannot verify EN_CHG off in setup mode: I2C error %d.", bq25798.lastError());
    } else if (bq25798.getEN_CHG()) {
      logger.log(LOG_ERR, "EN_CHG readback remains ON in setup mode.");
    }
  }
  bq25798.clearError();
}

void serviceCharger() {
  if (!settingsReady) {
    serviceUnconfiguredCharger();
    return;
  }
  static bool hasAttempted = false;
  static unsigned long lastAttempt = 0;

  if (chargerReady) {
    bq25798.readAllRegisters();
    if (!checkForError() && servicePowerOverrides(true) &&
        (configurationService.powerPending() || (applyChargeProfile() && serviceInputDetection()))) {
      return;
    }
    setChargerReady(false);
    lastAttempt = millis();
    hasAttempted = true;
    return;
  }

  const unsigned long now = millis();
  if (hasAttempted && now - lastAttempt < CHARGER_RECONNECT_INTERVAL_MILLIS) {
    return;
  }
  hasAttempted = true;
  lastAttempt = now;
  if (!i2cReady) {
    i2cReady = Wire.begin(hardware.pins.I2C_SDA, hardware.pins.I2C_SCL);
    if (!i2cReady) {
      logger.log(LOG_ERR, "I2C initialization failed; retrying later.");
      return;
    }
  }

  bq25798.clearError();
  if (!bq25798.begin()) {
    bq25798.clearError();
    logger.log(LOG_WARNING, "Charger not detected; retrying in 5 seconds.");
    return;
  }
  if (checkForError()) {
    return;
  }

  // Preserve the legacy first-boot reset, but do not reset on communication recovery.
  const bool reset = !chargerHasConnected && bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE;
  if (!onetimeSetupIfNeeded(false, reset)) {
    lastAttempt = millis();
    return;
  }
  bq25798.readAllRegisters();
  if (checkForError()) {
    return;
  }
  chargerHasConnected = true;
  setChargerReady(true);
  logger.log(LOG_INFO, "Charger connected and ready.");
  logger.log(LOG_INFO, "Battery: %s; max charge=%d mA; requested ICHG=%d mA; applied ICHG=%d mA", config.battery.cell.name.c_str(),
             config.battery.pack.maxChargeCurrent_mA, config.power.charger.ICHG_mA, bq25798.getICHG());
  logger.log(LOG_INFO, "Charge profile: %s; VREG=%d mV/pack; recharge offset=%d mV/pack", ChargeControl::name(config.power.charger.chargeProfile.mode),
             bq25798.getVREG(), bq25798.getVRECHG());
  if (haClient.readyToPublish()) {
    publishHAConfigurations();
  }
}

bool waitForBQCondition(bool (*condition)(), int timeoutMillis = 5000) {
  long startTime = millis();
  bq25798.readAllRegisters();
  while (!condition()) {
    if (checkForError()) {
      return false;
    }
    ledBlinker.loop();
    if (!firmwareUpdates.reserved()) ArduinoOTA.handle();
    // timers.tick(); // NO, do not use timers.tick() here, we do not want any side effects here, it might asynchronously change the state of IC in
    // rearmBackupMode() etc.
    if (millis() - startTime > timeoutMillis) {
      return false;
    }
    delay(10);
    bq25798.readAllRegisters();
  }
  // timers.tick();
  return true;
}

void rearmBackupMode() {
  if (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED) {
    logger.log(LOG_INFO, "VSYS uninterrupted backup mode is used, no need to re-arm.");
    return;
  }

  // Re-arm the backup mode by setting EN_BACKUP to false and then true again
  bq25798.readAllRegisters();

  logger.log(LOG_INFO, "Exiting backup mode and re-arming UPS...");

  // When a backup mode is entered automatically, the following happens:
  // DIS_ACDRV is set to TRUE, EN_OTG is set to TRUE, EN_ACDRV1 is set to FALSE,
  // PG is set to FALSE and VBUS_STAT is set to "Backup"
  //
  // So let's check if we are still in backup mode:

  if (bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE) {
    logger.log(LOG_ERR, "Error: VBUS_STAT is not BACKUP_MODE, is: %d", bq25798.getVBUS_STAT());
    return;
  }
  if (!bq25798.getDIS_ACDRV()) {
    logger.log(LOG_ERR, "In backup mode Error: ACDRV is not globally disabled, cannot re-arm.");
    return;
  }
  if (!bq25798.getEN_OTG()) {
    logger.log(LOG_ERR, "In backup mode Error: OTG is not active, cannot re-arm.");
    return;
  }

  // See page 37 of the BQ25798 datasheet:
  // If there is an adapter reconnected while the charger is in backup mode, the
  // user may transition the source which powers the PMID load from the battery
  // back to the adapter. The following sequence is used to switch from the
  // battery power back to ACIN1 while simultaneously re-arming the backup mode:
  // 1. Write BKUP_ACFET1_ON (REG0x16[0]) register bit to 1. Setting BKUP_ACFET1
  // _ON = 1 will cause the device to set DIS_ACDRV = 0 and EN_ACDRV1 = 1. After
  // that, backup mode is disabled, however, the charger remains in the normal
  // OTG mode. The ACFET1-RBFET1 is turned on to connect the adapter to VBUS.
  // The user must ensure the adapter voltage is equal to or higher than the
  // charger VOTG voltage setting, otherwise, the charger OTG output might back
  // drive the adapter connected to VBUS.
  // 2. Determine the source at ACIN1 is valid (is not in overvoltage and did
  // not fail poor source detection) by reading back EN_ACDRV1 as 1.
  // 3. Set EN_OTG = 0, in order to exit OTG mode and enter the forward charging
  // mode without PMID voltage crash. Setting BKUP_ACFET1_ON = 1, also clears
  // BKUP_ACFET1_ON to 0 and sets EN_BACKUP to 1.

  if (bq25798.getAC1_PRESENT_STAT() != BQ25798::AC1_PRESENT_STAT_t::AC1_PRESENT_STAT_PRESENT) {
    logger.log(LOG_ERR, "Error: AC1 is not present, cannot re-arm.");
    return;
  }

  // Disable charger to prevent any charging while we are in the OTG mode
  logger.log(LOG_INFO, "Disabling charger...");
  bq25798.setEN_CHG(false);  // disable the charger

  // BKUP_ACFET1_ON does the following:
  // - set DIS_ACDRV to 0 && set EN_ACDRV1 to 1 (enable ACDRV1)
  // - set EN_BACKUP to 0 (disable backup mode) -- why does it do this???
  // - set BKUP_ACFET1_ON to 1
  // it also sets the VBUS_STAT to OTG
  logger.log(LOG_INFO, "Setting BKUP_ACFET1_ON to 1...");
  bq25798.setBKUP_ACFET1_ON(true);  // turn on the ACFET1-RBFET1 to connect the adapter to VBUS

  logger.log(LOG_INFO, "Waiting for a confirmation of ACFET1 enabled...");
  if (!waitForBQCondition([]() { return bq25798.getEN_ACDRV1() == true; })) {
    logger.log(LOG_ERR, "Error: failed to turn ACDRV1 on.");
    return;
  }

  // EN_OTG should do the following when BKUP_ACFET1_ON is active:
  // - set EN_OTG to 0 (exit OTG mode)
  // - set EN_BACKUP to 1 (re-arm backup mode -- that's because BKUP_ACFET1_ON
  // is still set to 1)
  // - set BKUP_ACFET1_ON to 0
  // it also sets VBUS_STAT to normal input mode
  logger.log(LOG_INFO, "Proceeding to exit OTG mode...");
  bq25798.setEN_OTG(false);  // exit OTG mode and enter the forward charging
                             // mode without PMID voltage crash

  logger.log(LOG_INFO, "Waiting for a confirmation of OTG disabled and backup re-enabled...");
  if (!waitForBQCondition([]() { return bq25798.getEN_OTG() == false && bq25798.getEN_BACKUP() == true; })) {
    logger.log(LOG_ERR, "Error: failed to exit OTG mode and re-arm.");
    return;
  }

  logger.log(LOG_INFO, "Waiting for PG_STAT to be GOOD...");
  if (!waitForBQCondition([]() { return bq25798.getPG_STAT() == BQ25798::PG_STAT_t::PG_STAT_GOOD; })) {
    logger.log(LOG_ERR, "Error: failed to re-arm backup mode, PG_STAT is not GOOD.");
    return;
  }

  logger.log(LOG_INFO, "Backup mode re-armed.");
}

void handleMqttCommand(const MqttWorker::Command& command) {
  const auto& topicString = command.topic;
  const auto& payloadString = command.payload;
  logger.log(LOG_INFO, "Message arrived on topic %s, payload %s", topicString.c_str(), payloadString.c_str());
  if (firmwareMqtt.handleCommand(topicString.c_str(), reinterpret_cast<const uint8_t*>(payloadString.c_str()), payloadString.length())) {
    return;
  }
  if (firmwareUpdates.installing() || firmwareUpdates.rebootPending()) {
    logger.log(LOG_WARNING, "Ignoring charger/reset command during firmware installation.");
    return;
  }

  if (topicString == haClient.getCommandTopic(&haConfigChargeInhibit) || topicString == haClient.getCommandTopic(&haConfigBatterySupply)) {
    if (payloadString == "ON" || payloadString == "OFF") {
      const auto kind =
          topicString == haClient.getCommandTopic(&haConfigChargeInhibit) ? PowerOverride::Kind::CHARGE_INHIBIT : PowerOverride::Kind::BATTERY_SUPPLY;
      requestPowerOverride(kind, payloadString == "ON");
    } else {
      logger.log(LOG_WARNING, "Ignoring diagnostic override payload: expected ON or OFF.");
    }
    publishPowerOverrideStates(true);
    return;
  }

  if (!chargerReady) {
    logger.log(LOG_WARNING, "Ignoring charger command: charger unavailable.");
    return;
  }
  if (configurationService.powerPending()) {
    logger.log(LOG_WARNING, "Ignoring reset/reconfigure while settings application is pending.");
    return;
  }

  if (topicString == haClient.getCommandTopic(&haConfigResetButton)) {
    if (!onetimeSetupIfNeeded(true, true)) {
      setChargerReady(false);
    }
    return;
  } else if (topicString == haClient.getCommandTopic(&haConfigReconfigureButton)) {
    if (!onetimeSetupIfNeeded(true, false)) {
      setChargerReady(false);
    }
    publishHAConfigurations();
    return;
  }
}

const char* networkHostname() { return settingsReady ? sessionIdentity.value() : recoveryHostname; }

void setupWiFi() {
  logger.log(LOG_INFO, "Starting WiFi with saved credentials as %s...", networkHostname());
  // setHostname must precede mode/begin. No portal loop or reboot on connection failure.
  WiFi.setHostname(networkHostname());
  WiFi.mode(WIFI_STA);
  const auto wifiChange = wifiSettings.applyAtBoot();
  if (!wifiChange.ok()) logger.log(LOG_ERR, "Staged Wi-Fi activation failed: %s (%s).", Settings::statusName(wifiChange.status),
                                  wifiChange.detail ? wifiChange.detail : "Wi-Fi");
  Settings::WifiCredentials savedWifi;
  const auto saved = wifiSettings.current(savedWifi);
  const auto recovery = recoveryManager.begin(recoveryHostname + 10, settingsReady, millis(), saved.ok() && !savedWifi.ssid.empty());
  if (!recovery.ok()) logger.log(LOG_ERR, "Protected recovery unavailable: %s (%s).", Settings::statusName(recovery.status),
                                recovery.detail ? recovery.detail : "AP storage");
  else {
    // Deliberately USB-only: never send the AP password to syslog/MQTT or exports.
    Serial.printf("Recovery AP: %s; WPA2 password: %s; http://192.168.4.1/\n", recoveryManager.ssid().c_str(), recoveryManager.password().c_str());
    Serial.println("USB: help / recovery / recovery on / recovery off");
  }
  recoveryManager.tick(false, millis());
  WiFi.setAutoReconnect(true);
  wifiRetry.started(millis());
  WiFi.begin();
  configTime(0, 0, "pool.ntp.org", "time.cloudflare.com");  // Asynchronous SNTP; TLS never falls back to insecure mode.
}

bool isWiFiReady() { return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0); }

void logNetworkDiagnostics() {
  logger.log(LOG_INFO, "Network: WiFi status=%d, IP=%s, gateway=%s, DNS=%s, RSSI=%ld dBm, free heap=%u", static_cast<int>(WiFi.status()),
             WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(), WiFi.dnsIP().toString().c_str(), static_cast<long>(WiFi.RSSI()),
             static_cast<unsigned int>(ESP.getFreeHeap()));
}

bool reconnectWiFiIfNeeded() {
  const unsigned long now = millis();

  const auto change = wifiRetry.observe(now, isWiFiReady());
  if (change == DeviceNetwork::WifiChange::READY) {
    logger.log(LOG_INFO, "WiFi connection and IP address ready.");
    logNetworkDiagnostics();
    return true;  // Retry MQTT immediately after WiFi recovery.
  }

  if (change == DeviceNetwork::WifiChange::LOST) {
    haClient.setTransportAvailable(false);
    mqttSession = 0;
    mqttWorker.cancel();
    if (!connectionState.workerOwnsClient()) {
      connectionState.disconnected();
    }
    if (otaReady) {
      ArduinoOTA.end();
      otaReady = false;
    }
    logger.setSyslog(nullptr);
    delete syslog;
    syslog = nullptr;
    logger.log(LOG_WARNING, "WiFi connection or IP address lost; power service continues.");
  }

  // Give the core's automatic recovery time to finish before explicitly retrying.
  if (!wifiRetry.mayRetry(now)) {
    return false;
  }
  wifiRetry.started(now);
  if (!WiFi.reconnect()) {
    WiFi.begin();
  }
  return false;
}

void setupOTA() {
  if (!isWiFiReady() && !recoveryManager.active()) {
    if (otaReady) ArduinoOTA.end();
    otaReady = false;
    return;
  }
  if (otaReady) return;
  ArduinoOTA.setHostname(networkHostname());
  ArduinoOTA.onStart([]() {
    pushOTAActive = true;
    logger.log(LOG_INFO, "OTA Start");
  });
  ArduinoOTA.onEnd([]() {
    pushOTAActive = false;
    logger.log(LOG_INFO, "OTA End");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    pushOTAActive = false;
    if (error == OTA_AUTH_ERROR) {
      logger.log(LOG_ERR, "OTA Auth Failed");
    } else if (error == OTA_BEGIN_ERROR) {
      logger.log(LOG_ERR, "OTA Begin Failed");
    } else if (error == OTA_CONNECT_ERROR) {
      logger.log(LOG_ERR, "OTA Connect Failed");
    } else if (error == OTA_RECEIVE_ERROR) {
      logger.log(LOG_ERR, "OTA Receive Failed");
    } else if (error == OTA_END_ERROR) {
      logger.log(LOG_ERR, "OTA End Failed");
    }
  });
  ArduinoOTA.begin();
  otaReady = true;
  logger.log(LOG_INFO, "OTA service ready as %s.", networkHostname());
}

void logFirmwareIdentity() {
  logger.log(LOG_INFO, "UPS firmware %s; HW %s; MCU %s.", FIRMWARE_VERSION, hardware.versionName(),
             hardware.mcu() == Hardware::MCU::ESP32_C3 ? "ESP32-C3" : "ESP32");
}

void setupSyslog(IPAddress address) {
  if (syslog || static_cast<uint32_t>(address) == 0) return;
  syslog = new Syslog(udpClient, address, config.network.syslog.serverPort, config.network.syslog.myHostname.c_str(),
                      config.network.syslog.myAppname.c_str(), LOG_DAEMON);
  logger.setSyslog(syslog);
  logFirmwareIdentity();
  logRestartReport();
}

void setupMQTT() {
  if (!settingsReady) return;
  DeviceNetwork::BrokerSettings broker{};
  if (!Settings::mqttBrokerForSession(config, broker)) {
    logger.log(LOG_WARNING, "MQTT settings are incomplete or invalid. Check the broker settings in LAN configuration.");
    return;
  }
  networkWorkerReady = mqttWorker.begin(broker, sessionIdentity.value(), haClient.getAvailabilityTopic(), config.network.syslog.serverHostname,
                                         {firmwareMqtt.commandTopic(), haClient.getCommandTopic(&haConfigResetButton),
                                          haClient.getCommandTopic(&haConfigReconfigureButton), haClient.getCommandTopic(&haConfigChargeInhibit),
                                          hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED
                                              ? haClient.getCommandTopic(&haConfigBatterySupply)
                                              : String()});
  if (!networkWorkerReady) logger.log(LOG_ERR, "Cannot start connection worker; power service remains active.");
}

void publishHAConfigurations() {
  if (!settingsReady || !haClient.readyToPublish()) return;
  logger.log(LOG_INFO, "Publishing Home Assistant configurations...");

  const IPAddress ip = WiFi.localIP();
  haClient.setConfigurationUrl(ip == IPAddress(0, 0, 0, 0) ? String() : String("http://") + ip.toString() + "/");

  if (chargerReady) {
    haClient.setDeviceModel(String("UPS ") + bq25798.getPN_enum_string() + " - " + bq25798.getCELL_enum_string() + ", " + bq25798.getPWM_FREQ_enum_string());
  } else if (!chargerHasConnected) {
    haClient.setDeviceModel(String("UPS ") + hardware.versionName());
  }

  for (auto* entity : {&haConfigUptime, &haConfigBatteryTemperature, &haConfigBatteryPercent, &haConfigPBAT, &haConfigPBUS}) {
    entity->refreshInterval = 60 * ONE_SECOND_IN_MILLIS;
  }
  haConfigBatteryPercent.suggestedDisplayPrecision = 0;
  discoveryIndex = 0;
}

bool publishRegisterConfigurations(int i) {
  const auto& setting = bq25798.getSetting(i);
  const auto& info = bq25798.getHomeAssistantInfo(i);
  // Missing component metadata keeps the existing type-based discovery domain.
  const char* component = info.component == nullptr ? "" : info.component;
  const char* entityCategory = info.entity_category == nullptr ? "" : info.entity_category;
  const char* deviceClass = info.device_class == nullptr ? "" : info.device_class;
  const char* stateClass = info.state_class == nullptr ? "" : info.state_class;
  const char* icon = info.icon == nullptr ? "" : info.icon;
  const auto policy = Telemetry::registerPolicy(setting.name);
  if (policy == Telemetry::Policy::Disabled) {
    // Delete retained discovery from older firmware so excluded entities disappear from HA.
    if (setting.type == BQ25798::settings_type_t::BOOL) {
      return haClient.removeConfiguration(component[0] == '\0' ? "binary_sensor" : component, setting.name);
    }
    if (!haClient.removeConfiguration("sensor", setting.name)) {
      return false;
    }
    return setting.type != BQ25798::settings_type_t::ENUM ||
           (haClient.removeConfiguration(component[0] == '\0' ? "sensor" : component, String(setting.name) + "_enum") &&
            haClient.removeConfiguration("text", setting.name) &&
            (setting.range_low != 0 || setting.range_high != 1 || haClient.removeConfiguration("binary_sensor", setting.name)));
  }
  // Reuse entity configurations when republishing discovery after an MQTT reconnect.
  if (setting.type == BQ25798::settings_type_t::BOOL) {
    if (haConfig[i].configBinarySensor == nullptr) {
      haConfig[i].configBinarySensor = new HomeAssistant::EntityConfig{HomeAssistant::EntityBaseConfig{
          .component = component[0] == '\0' ? "binary_sensor" : component,
          .config_key = setting.name,
          .state_key = setting.name,
          .entity_category = entityCategory,
          // Legacy library classes status/control are not HA binary sensor classes.
          .device_class = std::strcmp(deviceClass, "status") == 0 || std::strcmp(deviceClass, "control") == 0 ? "" : deviceClass,
          .state_class = "",
          .unit_of_measurement = "",
          .name = setting.name,
          .icon = icon,
      }};
    }
  } else if (setting.type == BQ25798::settings_type_t::ENUM) {
    if (haConfig[i].configEnum == nullptr) {
      haConfig[i].configEnum = new HomeAssistant::EntityConfig{HomeAssistant::EntityBaseConfig{
          .component = component[0] == '\0' ? "sensor" : component,
          .config_key = String(setting.name) + "_enum",
          .state_key = String(setting.name) + "_enum",
          .entity_category = entityCategory,
          .device_class = "enum",
          .state_class = "",
          .unit_of_measurement = "",
          .name = setting.name,
          .icon = icon,
      }};
      for (const char* option : setting.strings_vector) {
        // Reserved encodings may share a label; HA needs the allowed states only once.
        bool exists = false;
        for (const char* existing : haConfig[i].configEnum->options) {
          if (std::strcmp(existing ? existing : "", option ? option : "") == 0) {
            exists = true;
            break;
          }
        }
        if (!exists) {
          haConfig[i].configEnum->options.push_back(option);
        }
      }
    }
    // Clear retained discovery for the former text entity before adding its replacement.
    if (!haClient.removeConfiguration("text", setting.name)) {
      return false;
    }
    if (haConfig[i].configSensor == nullptr) {
      haConfig[i].configSensor = new HomeAssistant::EntityConfig{HomeAssistant::EntityBaseConfig{
          .component = "sensor",
          .config_key = setting.name,
          .state_key = String(setting.name) + "_numeric",
          .entity_category = entityCategory,
          // Metadata describes the enum labels, not the raw numeric encoding.
          .device_class = "",
          .state_class = stateClass,
          .unit_of_measurement = fix_unit(setting.unit),
          .name = setting.name,
          .icon = icon,
      }};
    }
    if (setting.range_low == 0 && setting.range_high == 1 && haConfig[i].configBinarySensor == nullptr) {
      // If the enum is a boolean, create a binary sensor too
      haConfig[i].configBinarySensor = new HomeAssistant::EntityConfig{HomeAssistant::EntityBaseConfig{
          .component = "binary_sensor",
          .config_key = setting.name,
          .state_key = String(setting.name) + "_bool",
          .entity_category = entityCategory,
          // Enum device classes may be invalid for this auxiliary binary sensor.
          .device_class = "",
          .state_class = "",
          .unit_of_measurement = "",
          .name = setting.name,
          .icon = icon,
      }};
    }
  } else if (haConfig[i].configSensor == nullptr) {
    haConfig[i].configSensor = new HomeAssistant::EntityConfig{HomeAssistant::EntityBaseConfig{
        .component = component[0] == '\0' ? "sensor" : component,
        .config_key = setting.name,
        .state_key = setting.name,
        .entity_category = entityCategory,
        .device_class = deviceClass,
        .state_class = stateClass,
        .unit_of_measurement = fix_unit(setting.unit),
        .name = setting.name,
        .icon = icon,
    }};
  }
  for (auto* entity : {haConfig[i].configBinarySensor, haConfig[i].configSensor, haConfig[i].configEnum}) {
    if (entity != nullptr) {
      entity->refreshInterval = policy == Telemetry::Policy::Periodic ? 60 * ONE_SECOND_IN_MILLIS : 0;
      if (!haClient.publishConfiguration(entity)) {
        return false;
      }
    }
  }
  return true;
}

void serviceHADiscovery() {
  if (discoveryIndex < 0 || !haClient.readyToPublish()) {
    return;
  }
  static const std::array entities{&haConfigUptime, &haConfigBatteryType, &haConfigBatteryCapacity, &haConfigBatteryAlmostDepletedVoltage,
                                   &haConfigBatteryApprox80Voltage, &haConfigBatteryAlmostDepleted, &haConfigBatteryCellCount,
                                   &haConfigChargeProfile, &haConfigChargeVoltage, &haConfigBatteryTemperature, &haConfigBatteryPercent,
                                   &haConfigPBAT, &haConfigPBUS, &haConfigResetButton, &haConfigReconfigureButton, &haConfigChargeInhibit};
  constexpr int manualCount = entities.size();
  bool queued;
  if (discoveryIndex < manualCount) {
    queued = mqttWorker.canPublish() && haClient.publishConfiguration(entities[discoveryIndex]);
  } else if (discoveryIndex == manualCount) {
    queued = mqttWorker.canPublish() && (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED
                                             ? haClient.publishConfiguration(&haConfigBatterySupply)
                                             : haClient.removeConfiguration("switch", "force_battery_supply"));
  } else {
    // One register can produce up to four retained publications. Reserve room for the whole step.
    queued = mqttWorker.canPublish(4) && publishRegisterConfigurations(discoveryIndex - manualCount - 1);
  }
  if (!queued || ++discoveryIndex < manualCount + 1 + BQ25798::SETTINGS_COUNT) {
    return;
  }
  discoveryIndex = -1;
  logger.log(LOG_INFO, "Home Assistant configurations queued.");
  haClient.publishStateIfNeeded(&haConfigBatteryType, config.battery.cell.name);
  haClient.publishStateIfNeeded(&haConfigBatteryCapacity, config.battery.pack.capacity_mAh > 0 ? String(config.battery.pack.capacity_mAh) : "unknown");
  const int depletedCell_mV = config.battery.cell.approx20PercentCapacityUnderMaxLoad_mV;
  haClient.publishStateIfNeeded(&haConfigBatteryAlmostDepletedVoltage, depletedCell_mV > 0 ? String(depletedCell_mV) : "unknown");
  const int approx80Cell_mV = config.battery.cell.approx80PercentCapacity_mV;
  haClient.publishStateIfNeeded(&haConfigBatteryApprox80Voltage, approx80Cell_mV > 0 ? String(approx80Cell_mV) : "unknown");
  publishPowerOverrideStates();
  if (chargerReady) {
    haClient.publishStateIfNeeded(&haConfigChargeProfile, ChargeControl::name(config.power.charger.chargeProfile.mode));
    haClient.publishStateIfNeeded(&haConfigChargeVoltage, String(bq25798.getVREG() / ONE_VOLT_IN_MILLIVOLTS, 2));
  }
}

void reconnectMQTTIfNeeded(bool force) {
  static bool retryRequested = false;
  retryRequested |= force;
  if (!settingsReady || !networkWorkerReady) {
    return;
  }
  if (connectionState.workerOwnsClient()) {
    MqttWorker::ConnectionResult result;
    if (!mqttWorker.poll(result)) {
      return;
    }
    const bool connected = result.session && result.session == mqttWorker.session() && isWiFiReady();
    connectionState.completed(millis(), connected);
    if (isWiFiReady() && result.details.syslogIP) {
      setupSyslog(IPAddress(result.details.syslogIP));
    }
    if (!connected) {
      mqttWorker.cancel();
      logger.log(LOG_WARNING, "MQTT attempt failed: DNS=%d, state=%d, elapsed=%lu ms.", result.details.brokerResolved, result.details.mqttState,
                 static_cast<unsigned long>(result.details.elapsed));
      return;
    }
    retryRequested = false;
    mqttSession = result.session;
    mqttWorker.acceptSession(mqttSession);
    haClient.setTransportAvailable(true);
    chargerAvailabilityDirty = true;
    deviceAvailabilityDirty = true;
    char updateNonce[33];
    for (int i = 0; i < 4; ++i) {
      std::snprintf(updateNonce + 8 * i, 9, "%08lx", static_cast<unsigned long>(esp_random()));
    }
    firmwareMqtt.connected(updateNonce);
    logger.log(LOG_INFO, "MQTT connected as %s.", sessionIdentity.value());
    publishHAConfigurations();
    return;
  }
  if (mqttSession) {
    if (isWiFiReady() && mqttSession == mqttWorker.session()) {
      return;
    }
    mqttSession = 0;
    mqttWorker.cancel();
    haClient.setTransportAvailable(false);
    connectionState.disconnected();
    retryRequested = true;
    logger.log(LOG_WARNING, "MQTT connection lost; scheduling reconnect.");
  }
  if (connectionState.mayStart(millis(), isWiFiReady(), settingsReady, retryRequested) && mqttWorker.start(syslog == nullptr)) {
    connectionState.started(millis());
    retryRequested = false;
  }
}

void setupCommunication() {
  setupWiFi();
  setupMQTT();
  // OTA waits for an IP; DNS and MQTT handshakes run through the connection worker.
}

const char* resetReasonToString(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_UNKNOWN:
      return "Unknown";
    case ESP_RST_POWERON:
      return "Power-on reset";
    case ESP_RST_EXT:
      return "External pin reset";
    case ESP_RST_SW:
      return "Software reset";
    case ESP_RST_PANIC:
      return "Software panic reset";
    case ESP_RST_INT_WDT:
      return "Interrupt watchdog reset";
    case ESP_RST_TASK_WDT:
      return "Task watchdog reset";
    case ESP_RST_WDT:
      return "Other watchdog reset";
    case ESP_RST_DEEPSLEEP:
      return "Deep sleep reset";
    case ESP_RST_BROWNOUT:
      return "Brownout reset";
    case ESP_RST_SDIO:
      return "SDIO reset";
    default:
      return "Undefined reset reason";
  }
}

void logResetReason() {
  logger.log(LOG_INFO, "ESP32 reset reason: %s", resetReasonToString(esp_reset_reason()));
}

void logRestartReport() {
  static bool reported = false;
  if (reported) {
    return;
  }
  reported = true;
  logResetReason();

#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
  // The dump can survive subsequent reboots and application OTA uploads.
  const auto integrity = esp_core_dump_image_check();
  if (integrity == ESP_ERR_NOT_FOUND || integrity == ESP_ERR_INVALID_SIZE) {
    return;
  }
  if (integrity != ESP_OK) {
    logger.log(LOG_WARNING, "Stored core dump integrity check failed: %s", esp_err_to_name(integrity));
    return;
  }

  esp_core_dump_summary_t dump{};
  const auto result = esp_core_dump_get_summary(&dump);
  if (result != ESP_OK) {
    logger.log(LOG_WARNING, "Stored core dump summary unavailable: %s", esp_err_to_name(result));
    return;
  }

  logger.log(LOG_WARNING, "Stored core dump: task=%.*s pc=0x%08lx elf_sha=%.*s", static_cast<int>(sizeof(dump.exc_task)), dump.exc_task,
             static_cast<unsigned long>(dump.exc_pc), static_cast<int>(sizeof(dump.app_elf_sha256) - 1),
             reinterpret_cast<const char*>(dump.app_elf_sha256));
#if CONFIG_IDF_TARGET_ARCH_XTENSA
  const auto& trace = dump.exc_bt_info;
  constexpr size_t addressWidth = sizeof(uint32_t) * 2 + 3;  // Space, 0x and eight hex digits.
  constexpr size_t capacity = sizeof(trace.bt) / sizeof(trace.bt[0]);
  char addresses[capacity * addressWidth + 1] = {};
  for (size_t i = 0; i < trace.depth && i < capacity; ++i) {
    std::snprintf(addresses + i * addressWidth, addressWidth + 1, " 0x%08lx", static_cast<unsigned long>(trace.bt[i]));
  }
  logger.log(LOG_WARNING, "Stored core dump backtrace (corrupted=%d):%s", trace.corrupted, addresses);
#elif CONFIG_IDF_TARGET_ARCH_RISCV
  logger.log(LOG_WARNING, "Stored core dump registers: mcause=0x%08lx ra=0x%08lx", static_cast<unsigned long>(dump.ex_info.mcause),
             static_cast<unsigned long>(dump.ex_info.ra));
#endif
#endif
}

class FirmwareSettingsApplication : public Settings::Application {
 public:
  Settings::ApplyResult apply(const RuntimeSettings& desired) override {
    setChargeArm(false);
    if (!i2cReady) return {Settings::ApplyState::DEFERRED, "I2C unavailable"};
    if (powerOverrides.batterySupply) return {Settings::ApplyState::DEFERRED, "battery-supply test active"};
    bq25798.clearError();
    if (!bq25798.begin()) return {Settings::ApplyState::DEFERRED, "charger unavailable"};
    if (!Settings::inputReady(bq25798)) return {Settings::ApplyState::DEFERRED, "waiting for forward input"};
    const bool retryChanged = config.power.input.retryUnqualifiedAdapter != desired.power.input.retryUnqualifiedAdapter;
    Settings::copyPowerSettings(desired, config);  // Only non-network POD fields; keep the worker's borrowed strings intact.
    if (retryChanged) inputDetectionRetry.resetInput();
    const auto result = Settings::applyPowerSettings(config, hardware, bq25798, powerOverrides.inhibitsCharging());
    if (result.state == Settings::ApplyState::FAILED) setChargerReady(false);
    return result;
  }
};

FirmwareSettingsApplication settingsApplication;

void setup() {
  setupChargeArm();
  Serial.begin(115200);
  logFirmwareIdentity();

  {
    const auto result = Settings::loadForBoot(settingsStore, config, config, sessionIdentity);
    settingsReady = result.ok() && haClient.beginDevice(sessionIdentity.value(), hardware.versionName());
    if (settingsReady) {
      const auto service = configurationService.begin();
      settingsReady = service.ok();
      if (!service.ok()) logger.log(LOG_ERR, "Settings service unavailable: %s.", Settings::statusName(service.status));
    }
    if (result.ok() && !settingsReady) logger.log(LOG_ERR, "Cannot initialize session identity; normal charger control and MQTT remain disabled.");
    logger.log(settingsReady ? LOG_INFO : LOG_ERR, "Settings startup: %s (%s); configured=%d.", Settings::statusName(result.status),
               result.detail ? result.detail : "ups-settings/config", settingsReady);
  }
  std::snprintf(recoveryHostname, sizeof(recoveryHostname), "ups-setup-%012llx", static_cast<unsigned long long>(ESP.getEfuseMac() & 0xffffffffffffULL));
  ledBlinker.begin();
  i2cReady = Wire.begin(hardware.pins.I2C_SDA, hardware.pins.I2C_SCL);
  logger.log(LOG_INFO, "%s, HW %s: I2C SDA=GPIO%d, SCL=GPIO%d", networkHostname(), hardware.versionName(), hardware.pins.I2C_SDA, hardware.pins.I2C_SCL);
  logResetReason();

  serviceCharger();  // Establish power control before starting network services.
  setupCommunication();
  configurationWeb.setRecovery(&recoveryManager);
  configurationServer.begin();
  firmwareWorkerReady = firmwareBackend.begin();
  if (!firmwareWorkerReady) {
    firmwareUpdates.workerUnavailable();
    logger.log(LOG_ERR, "Firmware update worker unavailable; power service continues.");
  }
  configurationWeb.setFirmwareUpdates(&firmwareUpdates, &firmwareControls);

  timers.every(5 * ONE_SECOND_IN_MILLIS, [](void*) -> bool {
    haClient.publishStateIfNeeded(&haConfigUptime, String(millis() / ONE_SECOND_IN_MILLIS));
    haClient.publishStateIfNeeded(&haConfigBatteryType, config.battery.cell.name);
    haClient.publishStateIfNeeded(&haConfigBatteryCapacity, config.battery.pack.capacity_mAh > 0 ? String(config.battery.pack.capacity_mAh) : "unknown");
    const int depletedCell_mV = config.battery.cell.approx20PercentCapacityUnderMaxLoad_mV;
    haClient.publishStateIfNeeded(&haConfigBatteryAlmostDepletedVoltage, depletedCell_mV > 0 ? String(depletedCell_mV) : "unknown");
    const int approx80Cell_mV = config.battery.cell.approx80PercentCapacity_mV;
    haClient.publishStateIfNeeded(&haConfigBatteryApprox80Voltage, approx80Cell_mV > 0 ? String(approx80Cell_mV) : "unknown");
    if (chargerReady) {
      trackChanges();
      if (chargerReady) {
        sendCalculatedValues();
      }
    }
    return true;  // keep the timer active
  });
  timers.every(30 * ONE_SECOND_IN_MILLIS, [](void*) -> bool {
    if (chargerReady) {
      checkChargerStatus();
    }
    return true;  // keep the timer active
  });
  if (haClient.readyToPublish()) {
    publishHAConfigurations();
  }

  logger.log(LOG_INFO, "Ready.");
}

void adjustBlinkSpeed() {
  int newVBUS_STAT = static_cast<int>(bq25798.getVBUS_STAT());
  if (lastVBUS_STAT != newVBUS_STAT) {
    if (bq25798.getVBUS_STAT() == BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE) {
      ledBlinker.setSpeed(ONE_SECOND_IN_MILLIS * 1 / 5);  // for the BackupMode::PMID_WITH_SWITCHOVER
    } else if (bq25798.getVBUS_STAT() == BQ25798::VBUS_STAT_t::VBUS_STAT_NO_INPUT) {
      ledBlinker.setSpeed(ONE_SECOND_IN_MILLIS * 1 / 5);  // for the BackupMode::VSYS_UNINTERRUPTED
    } else if (bq25798.getVBUS_STAT() == BQ25798::VBUS_STAT_t::VBUS_STAT_OTG_MODE) {
      ledBlinker.setSpeed(ONE_SECOND_IN_MILLIS * 1 / 20);  // blink much faster in OTG-only mode
    } else {
      ledBlinker.setSpeed(ONE_SECOND_IN_MILLIS);  // slow blink speed in normal mode
    }
    lastVBUS_STAT = newVBUS_STAT;
  }
}

void checkForUPSModeChange() {
  if (hardware.powerPath() == Hardware::PowerPath::VSYS_UNINTERRUPTED) {
    logger.log(LOG_INFO, "VSYS uninterrupted backup mode is used, no need to check for UPS mode changes");
    return;
  }
  // If in full auto mode, re-arm backup mode if needed
  if (bq25798.getVBUS_STAT() == BQ25798::VBUS_STAT_t::VBUS_STAT_BACKUP_MODE) {
    // check if the power source is OK for sufficient time
    if (bq25798.getAC1_PRESENT_STAT() == BQ25798::AC1_PRESENT_STAT_t::AC1_PRESENT_STAT_PRESENT) {
      // AC1 is present
      if (backupRecoveryTask == nullptr) {
        logger.log(LOG_INFO, "AC1 detected (power OK?) in backup mode, waiting for it to be present and stable for %d seconds...",
                   config.ACRecoveryPeriodSeconds);
        backupRecoveryTask = timers.in(config.ACRecoveryPeriodSeconds * ONE_SECOND_IN_MILLIS, [](void*) -> bool {
          logger.log(LOG_INFO, "AC1 is present and stable for %d seconds, exiting backup mode and re-arming...", config.ACRecoveryPeriodSeconds);
          backupRecoveryTask = nullptr;
          if (chargerReady) {
            rearmBackupMode();
          }
          return false;  // stop the task after execution
        });
      }
    } else {
      // power source is not OK, cancel the backup recovery task
      if (backupRecoveryTask != nullptr) {
        logger.log(LOG_WARNING, "AC1 is not present, resetting backup recovery timer.");
        timers.cancel(backupRecoveryTask);  // cancel the task if AC1 is not present
        backupRecoveryTask = nullptr;
      }
    }

    // Enable the BACKUP mode if it accidentally got disabled (e.g. by enabling
    // the charger)
    if (!bq25798.getEN_BACKUP() && bq25798.getPG_STAT() == BQ25798::PG_STAT_t::PG_STAT_GOOD &&
        bq25798.getVBUS_STAT() != BQ25798::VBUS_STAT_t::VBUS_STAT_OTG_MODE) {
      logger.log(LOG_CRIT, "BACKUP mode is disabled (why?) but shouldn't be. Re-enabling it...");
      bq25798.setEN_BACKUP(true);  // re-enable BACKUP mode
    }
  }
}

void performDeviceAction(ConfigWeb::DeviceAction action) {
  if (action == ConfigWeb::DeviceAction::NONE) return;
  if (firmwareUpdates.reserved()) {
    logger.log(LOG_WARNING, "Ignoring recovery/reset action during a firmware installation request.");
    return;
  }
  if (action == ConfigWeb::DeviceAction::START_RECOVERY || action == ConfigWeb::DeviceAction::STOP_RECOVERY) {
    recoveryManager.request(action == ConfigWeb::DeviceAction::START_RECOVERY, millis());
    return;
  }
  if (action != ConfigWeb::DeviceAction::RESET_WIFI && action != ConfigWeb::DeviceAction::RESET_SETTINGS) return;
  if (action == ConfigWeb::DeviceAction::RESET_SETTINGS) {
    const auto reset = settingsStore.resetForCommissioning();
    if (!reset.ok()) {
      logger.log(LOG_ERR, "Settings reset failed: %s (%s).", Settings::statusName(reset.status), reset.detail ? reset.detail : "storage");
      return;
    }
    setChargeArm(false);
    if (i2cReady) bq25798.setEN_CHG(false);  // Best effort on legacy hardware; next boot remains unconfigured.
  }
  if (action == ConfigWeb::DeviceAction::RESET_WIFI || action == ConfigWeb::DeviceAction::RESET_SETTINGS) {
    const auto reset = wifiSettings.reset();
    if (!reset.ok()) {
      logger.log(LOG_ERR, "Wi-Fi reset failed: %s (%s).", Settings::statusName(reset.status), reset.detail ? reset.detail : "storage");
      // A committed commissioning marker must take effect even if SDK clearing failed.
      if (action == ConfigWeb::DeviceAction::RESET_SETTINGS) ESP.restart();
      return;
    }
    ESP.restart();
  }
}

void serviceRecoverySerial() {
  for (int budget = 32; budget > 0 && Serial.available(); --budget) {
    const auto command = recoveryCommands.feed(static_cast<char>(Serial.read()));
    if (command == Recovery::Command::NONE) continue;
    if (firmwareUpdates.reserved() && command != Recovery::Command::SHOW && command != Recovery::Command::HELP) {
      Serial.println("Firmware installation reserved; recovery/reset commands unavailable.");
      continue;
    }
    if (command == Recovery::Command::START) recoveryManager.request(true, millis());
    else if (command == Recovery::Command::STOP) recoveryManager.request(false, millis());
    else if (command == Recovery::Command::RESET_WIFI) performDeviceAction(ConfigWeb::DeviceAction::RESET_WIFI);
    else if (command == Recovery::Command::RESET_SETTINGS) performDeviceAction(ConfigWeb::DeviceAction::RESET_SETTINGS);
    else if (command == Recovery::Command::SHOW && recoveryManager.available()) {
      Serial.printf("Recovery AP: %s; WPA2 password: %s; http://192.168.4.1/; active=%d\n", recoveryManager.ssid().c_str(),
                    recoveryManager.password().c_str(), recoveryManager.active());
    } else {
      Serial.println("USB commands: help | recovery | recovery on | recovery off | wifi reset FORGET WIFI | settings reset RESET SETTINGS");
    }
  }
}

FirmwareUpdate::Error FirmwareControls::validateInstall(const char* version) const {
  if (!firmwareWorkerReady) return FirmwareUpdate::Error::WORKER;
  if (pushOTAActive || configurationWeb.actionPending() || configurationServer.actionPending() || powerOverrides.batterySupply)
    return FirmwareUpdate::Error::BUSY;
  return firmwareUpdates.validateInstall(version);
}
FirmwareUpdate::Error FirmwareControls::requestInstall(const char* version) {
  const auto result = validateInstall(version);
  firmwareUpdates.recordCommandResult(result);
  if (result != FirmwareUpdate::Error::NONE) return result;
  const auto queued = firmwareUpdates.requestInstall(version);
  if (queued == FirmwareUpdate::Error::NONE) {
    configurationService.setLocked(true);
    configurationWeb.setWritesLocked(true);
  }
  return queued;
}
FirmwareUpdate::Error FirmwareControls::requestCheck() {
  if (!firmwareWorkerReady) return FirmwareUpdate::Error::WORKER;
  if (firmwareUpdates.reserved()) return FirmwareUpdate::Error::BUSY;
  firmwareUpdates.requestCheck();
  firmwareUpdates.recordCommandResult(FirmwareUpdate::Error::NONE);
  return FirmwareUpdate::Error::NONE;
}
FirmwareUpdate::Error FirmwareControls::cancel() {
  if (!firmwareUpdates.cancelQueuedInstall()) return FirmwareUpdate::Error::BUSY;
  configurationService.setLocked(false);
  configurationWeb.setWritesLocked(false);
  firmwareUpdates.recordCommandResult(FirmwareUpdate::Error::NONE);
  return FirmwareUpdate::Error::NONE;
}

void serviceFirmwareUpdates() {
  if (!firmwareWorkerReady) return;
  const std::time_t now = std::time(nullptr);
  struct tm clock{};
  gmtime_r(&now, &clock);
  // Same plausibility check as the installed Arduino getLocalTime(), without a wait loop.
  const bool timeReady = clock.tm_year > 2016 - 1900;
  const bool mayInstall = !pushOTAActive && !configurationWeb.actionPending() && !configurationServer.actionPending() && !powerOverrides.batterySupply &&
                          !configurationService.powerPending();
  firmwareUpdates.tick(millis(), isWiFiReady(), timeReady, mayInstall);
  static auto previous = FirmwareUpdate::State::IDLE;
  if (previous != firmwareUpdates.state()) {
    previous = firmwareUpdates.state();
    logger.log(LOG_INFO, "Firmware update state=%s; last error=%s; checked version=%s.", FirmwareUpdate::stateName(previous),
               FirmwareUpdate::errorName(firmwareUpdates.error()), firmwareUpdates.hasOffer() ? firmwareUpdates.offer().version : "unknown");
    if (previous == FirmwareUpdate::State::FAILED && firmwareUpdates.error() == FirmwareUpdate::Error::NETWORK) {
      const auto& network = firmwareUpdates.networkDiagnostics();
      logger.log(LOG_ERR, "Firmware HTTPS: stage=%s redirects=%u elapsed_ms=%u http=%d sdk=0x%x tls_sdk=0x%x tls=%d verify=0x%x errno=%d utc=%lld.",
                 FirmwareUpdate::networkStageName(network.stage), unsigned(network.redirects), unsigned(network.elapsedMs), network.httpStatus,
                 unsigned(network.sdkError), unsigned(network.tlsSdkError), network.tlsError, unsigned(network.verifyFlags), network.socketError,
                 static_cast<long long>(now));
      logger.log(LOG_ERR, "Firmware HTTPS heap: before=%u largest=%u; failure=%u largest=%u.", unsigned(network.heapBefore), unsigned(network.largestBefore),
                 unsigned(network.heapAtFailure), unsigned(network.largestAtFailure));
    } else if (previous == FirmwareUpdate::State::FAILED && firmwareUpdates.error() == FirmwareUpdate::Error::FLASH) {
      const auto& flash = firmwareUpdates.flashDiagnostics();
      logger.log(LOG_ERR, "Firmware flash: stage=%s update_error=%u bytes_accepted=%u heap=%u largest=%u.", FirmwareUpdate::flashStageName(flash.stage),
                 unsigned(flash.updateError), unsigned(flash.bytesAccepted), unsigned(flash.heapAtFailure), unsigned(flash.largestAtFailure));
    }
  }
  static bool rebootScheduled = false;
  static uint32_t rebootAt = 0;
  if (firmwareUpdates.rebootPending()) {
    if (!rebootScheduled) {
      rebootScheduled = true;
      rebootAt = millis();
    }
    if (uint32_t(millis() - rebootAt) >= 1000) ESP.restart();
  }
}

void loop() {
  serviceFirmwareUpdates();
  configurationService.setLocked(firmwareUpdates.reserved());
  configurationWeb.setWritesLocked(firmwareUpdates.reserved());
  if (settingsReady && !firmwareUpdates.installing() && !firmwareUpdates.rebootPending() && configurationService.tick(settingsApplication, millis())) {
    setChargeArm(chargerReady && bq25798.getEN_CHG() && !powerOverrides.inhibitsCharging());
    overrideChargeArmRevoked = powerOverrides.inhibitsCharging();
  }
  serviceCharger();
  publishPowerOverrideStates();

  // Process the timers and event handlers
  if (chargerReady) {
    adjustBlinkSpeed();
  }
  ledBlinker.loop();
  const bool wifiRecovered = reconnectWiFiIfNeeded();
  recoveryManager.tick(isWiFiReady(), millis());
  serviceRecoverySerial();
  timers.tick();  // DO NOT call timers.tick() from anywhere else! It might cause side effects like a recursion or overlaps in the code flow.
  setupOTA();
  if (otaReady && !firmwareUpdates.reserved()) ArduinoOTA.handle();
  reconnectMQTTIfNeeded(wifiRecovered);
  mqttWorker.pollPublishes(haClient, logger);
  if (auto command = mqttWorker.pollCommand(); command && mqttSession && command->session == mqttSession && mqttSession == mqttWorker.session()) {
    handleMqttCommand(*command);
  }
  configurationServer.loop(networkHostname(), {chargerReady ? batteryCellCount() : 0, chargerReady}, recoveryManager.active());
  performDeviceAction(configurationWeb.takeAction(millis()));
  if (!firmwareUpdates.reserved() && configurationWeb.restartDue(millis())) ESP.restart();
  if (chargerAvailabilityDirty && haClient.publishChargerAvailability(chargerReady)) {
    chargerAvailabilityDirty = false;
  }
  if (deviceAvailabilityDirty && haClient.publishAvailability(true)) deviceAvailabilityDirty = false;
  firmwareMqtt.publish();
  serviceHADiscovery();
  if (discoveryIndex < 0) {
    haClient.serviceStates();
  }

  if (chargerReady && hardware.powerPath() == Hardware::PowerPath::PMID_WITH_SWITCHOVER) {
    checkForUPSModeChange();  // check if the UPS mode has changed
  }

  delay(20);  // not too long to not interfere with the fastest possible LED blinking
}
