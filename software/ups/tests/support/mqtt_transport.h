#pragma once

#include "homeassistant_mqtt.h"

class TestMqttTransport : public HomeAssistant::Transport {
 public:
  explicit TestMqttTransport(PubSubClient& client) : client(client) {}

  bool publish(const String& topic, const String& value, HomeAssistant::EntityConfig* state = nullptr) override {
    if (!client.publish(topic.c_str(), value.c_str(), true)) {
      return false;
    }
    if (state) {
      pending.emplace_back(state, value);
    }
    return true;
  }

  void complete(HomeAssistant::MQTT& mqtt, bool sent = true) {
    for (auto& publication : pending) {
      mqtt.stateWritten(*publication.first, std::move(publication.second), sent);
    }
    pending.clear();
  }

 private:
  PubSubClient& client;
  std::vector<std::pair<HomeAssistant::EntityConfig*, String>> pending;
};
