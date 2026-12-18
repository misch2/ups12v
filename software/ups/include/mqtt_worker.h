#pragma once

#include <WiFi.h>
#include <device_mqtt_worker.h>

#include <array>
#include <atomic>
#include <memory>

#include "homeassistant_mqtt.h"

// Only this worker uses the MQTT client and its socket after begin().
class MqttWorker : public HomeAssistant::Transport {
 public:
  struct ConnectionResult {
    DeviceNetwork::ConnectResult details{};
    uint32_t session = 0;
  };

  struct Command {
    uint32_t session;
    String topic;
    String payload;
  };

  bool begin(DeviceNetwork::BrokerSettings settings, const char* id, String availability, String syslog,
             std::array<String, 5> subscriptions);
  bool start(bool resolveSyslog);
  bool poll(ConnectionResult& result);
  void acceptSession(uint32_t session) { acceptedSession = session; }
  uint32_t session() const { return connectedSession.load(); }
  void cancel();
  bool canPublish(size_t count = 1) const;
  bool publish(const String& topic, const String& value, HomeAssistant::EntityConfig* state = nullptr) override;
  void pollPublishes(HomeAssistant::MQTT& sink, Logger& logger);
  std::unique_ptr<Command> pollCommand();

 private:
  static constexpr size_t kPublishDepth = 6;
  static constexpr size_t kPacketSize = 2048;
  struct Publish {
    uint32_t session;
    String topic;
    String payload;
    HomeAssistant::EntityConfig* state;
    bool attempted;
    bool sent;
  };

  static void task(void* context);
  void run();
  ConnectionResult connect(bool resolveSyslog);
  void close();
  void receive(char* topic, const uint8_t* payload, unsigned int length);

  WiFiClient socket;
  PubSubClient client{socket};
  DeviceNetwork::BrokerSettings broker{};
  String deviceId;
  String availabilityTopic;
  String syslogHostname;
  std::array<String, 5> subscriptions;

  QueueHandle_t jobs = nullptr;
  QueueHandle_t results = nullptr;
  QueueHandle_t outgoing = nullptr;
  QueueHandle_t completed = nullptr;
  QueueHandle_t incoming = nullptr;
  std::atomic<uint32_t> connectedSession{0};
  std::atomic<bool> disconnectRequested{false};
  uint32_t lastSession = 0;      // Worker only.
  uint32_t acceptedSession = 0;  // Main loop only.
  size_t outstanding = 0;       // Main loop only, covers both publication queues and the worker's active write.
};
