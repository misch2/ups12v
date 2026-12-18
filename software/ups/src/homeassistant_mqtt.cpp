#include "homeassistant_mqtt.h"

#include <device_ha_mqtt.h>

#include <cstring>
#include <utility>

namespace HomeAssistant {
namespace {
bool hasText(const char* value) { return value && *value; }
bool same(const char* value, const char* expected) { return value && std::strcmp(value, expected) == 0; }
}  // namespace

bool MQTT::beginDevice(const char* name, const char* version) {
  if (!DeviceIdentity::validStored(name) || !version) return false;
  if (identity.ready()) return deviceName == name && hwVersion == version;
  String ownedName = name;
  String ownedVersion = version;
  if (ownedName.length() != std::strlen(name) || ownedVersion.length() != std::strlen(version)) return false;
  if (!identity.bind(name)) return false;
  deviceName = std::move(ownedName);
  hwVersion = std::move(ownedVersion);
  return true;
}

const char* mqttStateDescription(int state) {
  switch (state) {
    case MQTT_CONNECTION_TIMEOUT:
      return "response timeout";
    case MQTT_CONNECTION_LOST:
      return "connection lost";
    case MQTT_CONNECT_FAILED:
      return "TCP connection failed";
    case MQTT_DISCONNECTED:
      return "disconnected";
    case MQTT_CONNECTED:
      return "connected";
    case MQTT_CONNECT_BAD_PROTOCOL:
      return "protocol rejected";
    case MQTT_CONNECT_BAD_CLIENT_ID:
      return "client ID rejected";
    case MQTT_CONNECT_UNAVAILABLE:
      return "broker unavailable";
    case MQTT_CONNECT_BAD_CREDENTIALS:
      return "credentials rejected";
    case MQTT_CONNECT_UNAUTHORIZED:
      return "not authorized";
    default:
      return "unknown state";
  }
}

String MQTT::getConfigTopic(EntityConfig* config) {
  if (config == nullptr || !identity.ready() || !hasText(config->base.component)) {
    return "";
  };
  return DeviceNetwork::discoveryTopic(config->base.component, deviceName, config->base.config_key);
};

String MQTT::getStateTopic(EntityConfig* config) {
  if (config == nullptr || !identity.ready()) {
    return "";
  };
  return "bq25798ups/" + deviceName + "/state/" + config->base.state_key;
};

String MQTT::getCommandTopic(EntityConfig* config) {
  if (config == nullptr || !identity.ready()) {
    return "";
  };
  return "bq25798ups/" + deviceName + "/command/" + config->base.state_key;
};

String MQTT::getChargerAvailabilityTopic() { return identity.ready() ? "bq25798ups/" + deviceName + "/charger/availability" : String(); }
String MQTT::getAvailabilityTopic() { return identity.ready() ? "bq25798ups/" + deviceName + "/availability" : String(); }
bool MQTT::publishAvailability(bool available) {
  return readyToPublish() && transport.publish(getAvailabilityTopic(), available ? "online" : "offline");
}

bool MQTT::publishChargerAvailability(bool available) {
  return readyToPublish() && transport.publish(getChargerAvailabilityTopic(), available ? "online" : "offline");
}

bool MQTT::publishConfiguration(EntityConfig* config, const char* payloadInstall) {
  if (!readyToPublish() || config == nullptr) {
    return false;
  }
  const EntityBaseConfig& base = config->base;
  if (!hasText(base.component)) {
    logger.log(LOG_ERR, "Component is empty for %s, cannot publish HomeAssistant config", base.config_key.c_str());
    return false;
  }
  const String config_topic = getConfigTopic(config);
  const String state_topic = getStateTopic(config);
  const String command_topic = getCommandTopic(config);

  JsonDocument doc;
  doc["state_topic"] = state_topic;
  auto availability = doc["availability"].to<JsonArray>();
  availability.add<JsonObject>()["topic"] = getAvailabilityTopic();
  if (!base.independentOfCharger) availability.add<JsonObject>()["topic"] = getChargerAvailabilityTopic();
  if (same(base.component, "update")) {
    auto checked = availability.add<JsonObject>();
    checked["topic"] = state_topic;
    checked["value_template"] = "{{ 'online' if value_json['details']['checked'] else 'offline' }}";
  }
  doc["availability_mode"] = "all";
  doc["device"]["manufacturer"] = "Michal Schwarz";
  doc["device"]["model"] = deviceModel;
  doc["device"]["hw_version"] = hwVersion;
  doc["device"]["sw_version"] = FIRMWARE_VERSION;
  if (configurationUrl.length()) doc["device"]["configuration_url"] = configurationUrl;

  JsonArray identifiers = doc["device"]["identifiers"].to<JsonArray>();
  identifiers.add(deviceName);
  doc["device"]["name"] = deviceName;
  doc["enabled_by_default"] = true;
  if (hasText(base.entity_category)) {
    // Read-only entities may expose configuration values, but HA only accepts diagnostic here.
    const bool isSensor = same(base.component, "sensor") || same(base.component, "binary_sensor");
    doc["entity_category"] = isSensor && same(base.entity_category, "config") ? "diagnostic" : base.entity_category;
  }
  if (hasText(base.device_class)) {
    doc["device_class"] = base.device_class;
  }
  if (same(base.device_class, "enum")) {
    JsonArray options = doc["options"].to<JsonArray>();
    for (const char* option : config->options) {
      options.add(option ? option : "");
    }
  }
  if (!same(base.device_class, "enum") && hasText(base.state_class)) {
    doc["state_class"] = base.state_class;
  }
  if (!same(base.device_class, "enum") && hasText(base.unit_of_measurement)) {
    doc["unit_of_measurement"] = base.unit_of_measurement;
  }
  if (hasText(base.icon)) {
    doc["icon"] = base.icon;
  }
  if (!same(base.component, "update")) doc["force_update"] = config->refreshInterval > 0;
  if (config->refreshInterval > 0) {
    doc["expire_after"] = 300;
  }
  if (config->suggestedDisplayPrecision >= 0) {
    doc["suggested_display_precision"] = config->suggestedDisplayPrecision;
  }
  if (hasText(base.name)) {
    doc["name"] = base.name;  // use the provided name if available
  } else {
    doc["name"] = base.config_key;  // otherwise use the config key as the name
  }
  doc["unique_id"] = deviceName + "_" + base.config_key;
  // Keep initial HA entity IDs independent of display names; existing registry IDs are preserved.
  String entityId = deviceName + "_" + base.config_key;
  entityId.toLowerCase();
  for (unsigned int i = 0; i < entityId.length(); i++) {
    const char c = entityId[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
      entityId[i] = '_';
    }
  }
  doc["default_entity_id"] = String(base.component) + "." + entityId;

  if (same(base.component, "binary_sensor") || same(base.component, "switch")) {
    doc["payload_on"] = "ON";
    doc["payload_off"] = "OFF";
    if (same(base.component, "switch")) {
      doc["command_topic"] = command_topic;
      doc["retain"] = false;
      doc["optimistic"] = false;
    }
  } else if (same(base.component, "text")) {
    doc["command_topic"] = command_topic;
  } else if (same(base.component, "update")) {
    doc["value_template"] = "{{ value_json['update'] | to_json }}";
    doc["json_attributes_topic"] = state_topic;
    doc["json_attributes_template"] = "{{ value_json['details'] | to_json }}";
    doc["retain"] = false;
    if (payloadInstall && *payloadInstall) {
      doc["command_topic"] = command_topic;
      doc["payload_install"] = payloadInstall;
    }
  } else if (same(base.component, "button")) {
    doc["command_topic"] = command_topic;
    doc["payload_press"] = "PRESS";  // payload to send when the button is pressed
  }

  String serialized;
  if (doc.overflowed() || serializeJson(doc, serialized) != measureJson(doc) || !transport.publish(config_topic, serialized)) {
    return false;
  }
  config->hasSentState = false;  // Repopulate states after discovery.
  return true;
}

void MQTT::setDeviceModel(String model) { this->deviceModel = model; }

bool MQTT::removeConfiguration(String component, String configKey) {
  if (!readyToPublish()) return false;
  const String topic = "homeassistant/" + component + "/" + deviceName + "/" + configKey + "/config";
  return transport.publish(topic, "");
}

void MQTT::setTransportAvailable(bool available) {
  transportAvailable = available;
  if (!available) {
    while (firstPending) {
      auto& config = *firstPending;
      firstPending = config.nextPending;
      config.nextPending = nullptr;
      config.pending = false;
      config.forcePending = false;
      config.desiredValue = String();
    }
    lastPending = nullptr;
  }
}

bool MQTT::stateDue(const EntityConfig& config, const String& value) const {
  return !config.hasSentState || value != config.lastSentValue ||
         (config.refreshInterval > 0 && millis() - config.lastSentMillis >= config.refreshInterval);
}

void MQTT::enqueueState(EntityConfig& config) {
  if (lastPending) {
    lastPending->nextPending = &config;
  } else {
    firstPending = &config;
  }
  lastPending = &config;
}

void MQTT::publishStateIfNeeded(EntityConfig* config, String value, bool force) {
  if (!readyToPublish() || !config || (!force && !config->pending && !config->inFlight && !stateDue(*config, value))) {
    return;
  }
  config->desiredValue = std::move(value);
  config->forcePending |= force;
  if (!config->pending && !config->inFlight) {
    enqueueState(*config);
  }
  config->pending = true;
}

void MQTT::serviceStates() {
  if (!readyToPublish()) {
    return;
  }
  // Coalesce to one latest value per entity and limit work on each pass through loop().
  for (int remaining = 8; firstPending && remaining > 0; --remaining) {
    auto& config = *firstPending;
    const bool due = config.forcePending || stateDue(config, config.desiredValue);
    if (due && !transport.publish(getStateTopic(&config), config.desiredValue, &config)) {
      return;
    }
    firstPending = config.nextPending;
    if (!firstPending) {
      lastPending = nullptr;
    }
    config.nextPending = nullptr;
    config.pending = config.forcePending = false;
    config.inFlight = due;
    config.desiredValue = String();
  }
}

void MQTT::stateWritten(EntityConfig& config, String value, bool sent) {
  config.inFlight = false;
  if (sent) {
    config.lastSentValue = std::move(value);
    config.lastSentMillis = millis();
    config.hasSentState = true;
  }
  if (!readyToPublish()) {
    config.pending = config.forcePending = false;
    config.desiredValue = String();
  } else if (config.pending) {
    enqueueState(config);
  } else if (!sent) {
    publishStateIfNeeded(&config, std::move(value), true);
  }
}

}  // namespace HomeAssistant
