#include "boot_settings.h"

#include <utility>

namespace Settings {
Result loadForBoot(Store& store, const RuntimeSettings& bridgeDefaults, RuntimeSettings& active, DeviceIdentity& identity) {
  RuntimeSettings candidate;
  const auto loaded = store.load(candidate);
  bool seeded = false;
  if (loaded.status == Status::UNCONFIGURED) {
    active = RuntimeSettings{};  // Do not offer old compiled credentials or battery presets after an explicit reset.
    return loaded;
  }
  if (loaded.status == Status::MISSING) {
    if (!DeviceIdentity::validNew(bridgeDefaults.network.mqtt.haDeviceName.c_str())) return {Status::INVALID_SETTINGS, "device identifier"};
    const auto seed = store.seedIfMissing(bridgeDefaults);
    if (!seed.ok()) return seed;
    const auto reloaded = store.load(candidate);
    if (!reloaded.ok()) return reloaded;
    seeded = seed.status == Status::SEEDED;
  } else if (!loaded.ok()) {
    return loaded;  // No fallback to compiled settings on malformed/newer/incompatible data.
  }
  if (!DeviceIdentity::validStored(candidate.network.mqtt.haDeviceName.c_str())) return {Status::INVALID_SETTINGS, "device identifier"};
  if (!identity.bind(candidate.network.mqtt.haDeviceName.c_str())) return {Status::IDENTITY_MISMATCH};
  active = std::move(candidate);
  return {seeded ? Status::SEEDED : Status::OK};
}

bool mqttBrokerForSession(const RuntimeSettings& active, DeviceNetwork::BrokerSettings& broker) {
  const auto& mqtt = active.network.mqtt;
  if (mqtt.serverPort < 1 || mqtt.serverPort > 65535) {
    return false;
  }
  const bool anonymous = mqtt.user.length() == 0;
  const char* password = mqtt.password.length() ? mqtt.password.c_str() : "";
  const auto auth = anonymous ? DeviceNetwork::MqttAuth::ANONYMOUS : DeviceNetwork::MqttAuth::USER_PASSWORD;
  const DeviceNetwork::BrokerSettings candidate{mqtt.serverHostname.c_str(), static_cast<uint16_t>(mqtt.serverPort),
                                                anonymous ? nullptr : mqtt.user.c_str(), anonymous ? nullptr : password};
  if (!DeviceNetwork::validBroker(candidate, auth)) {
    return false;
  }
  broker = candidate;
  return true;
}
}  // namespace Settings
