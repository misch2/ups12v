#include "mqtt_worker.h"

#include <cstring>
#include <new>
#include <utility>

bool MqttWorker::begin(DeviceNetwork::BrokerSettings settings, const char* id, String availability, String syslog,
                       std::array<String, 5> topics) {
  if (jobs || !id || !*id || !availability.length()) {
    return false;
  }
  deviceId = id;
  if (deviceId.length() != std::strlen(id) || !client.setBufferSize(kPacketSize)) {
    return false;
  }
  broker = settings;
  availabilityTopic = std::move(availability);
  syslogHostname = std::move(syslog);
  subscriptions = std::move(topics);
  client.setKeepAlive(60);
  client.setSocketTimeout(5);
  client.setCallback([this](char* topic, uint8_t* payload, unsigned int length) { receive(topic, payload, length); });

  jobs = xQueueCreate(1, sizeof(bool));
  results = xQueueCreate(1, sizeof(ConnectionResult));
  outgoing = xQueueCreate(kPublishDepth, sizeof(Publish*));
  completed = xQueueCreate(kPublishDepth, sizeof(Publish*));
  incoming = xQueueCreate(4, sizeof(Command*));
  if (jobs && results && outgoing && completed && incoming && xTaskCreate(task, "ups-mqtt", 4096, this, 1, nullptr) == pdPASS) {
    return true;
  }
  for (auto* queue : {&jobs, &results, &outgoing, &completed, &incoming}) {
    if (*queue) {
      vQueueDelete(*queue);
      *queue = nullptr;
    }
  }
  return false;
}

bool MqttWorker::start(bool resolveSyslog) {
  if (!jobs || outstanding || session()) {
    return false;
  }
  disconnectRequested.store(false);
  return xQueueSend(jobs, &resolveSyslog, 0) == pdTRUE;
}

bool MqttWorker::poll(ConnectionResult& result) {
  return results && xQueueReceive(results, &result, 0) == pdTRUE;
}

void MqttWorker::cancel() {
  acceptedSession = 0;
  disconnectRequested.store(true);
}

bool MqttWorker::canPublish(size_t count) const {
  return acceptedSession && acceptedSession == session() && count <= kPublishDepth - outstanding;
}

bool MqttWorker::publish(const String& topic, const String& value, HomeAssistant::EntityConfig* state) {
  if (!canPublish() || !topic.length() || MQTT_MAX_HEADER_SIZE + 2 + topic.length() + value.length() > kPacketSize) {
    return false;
  }
  auto* packet = new (std::nothrow) Publish{acceptedSession, topic, value, state, false, false};
  if (!packet) {
    return false;
  }
  if (packet->topic.length() != topic.length() || packet->payload.length() != value.length() || xQueueSend(outgoing, &packet, 0) != pdTRUE) {
    delete packet;
    return false;
  }
  ++outstanding;
  return true;
}

void MqttWorker::pollPublishes(HomeAssistant::MQTT& sink, Logger& logger) {
  Publish* packet = nullptr;
  while (completed && xQueueReceive(completed, &packet, 0) == pdTRUE) {
    std::unique_ptr<Publish> completedPacket(packet);
    --outstanding;
    if (packet->attempted && !packet->sent) {
      logger.log(LOG_WARNING, "MQTT write failed for %s; reconnect scheduled.", packet->topic.c_str());
    }
    if (packet->state) {
      sink.stateWritten(*packet->state, std::move(packet->payload), packet->sent && packet->session == acceptedSession);
    }
  }
}

std::unique_ptr<MqttWorker::Command> MqttWorker::pollCommand() {
  Command* command = nullptr;
  if (incoming && xQueueReceive(incoming, &command, 0) == pdTRUE) {
    return std::unique_ptr<Command>(command);
  }
  return {};
}

void MqttWorker::task(void* context) {
  static_cast<MqttWorker*>(context)->run();
}

void MqttWorker::run() {
  for (;;) {
    if (disconnectRequested.exchange(false)) {
      close();
    }
    bool resolveSyslog;
    if (xQueueReceive(jobs, &resolveSyslog, 0) == pdTRUE) {
      const auto result = connect(resolveSyslog);
      xQueueOverwrite(results, &result);
    }
    if (session() && !client.loop()) {
      close();
    }
    Publish* packet = nullptr;
    if (xQueueReceive(outgoing, &packet, pdMS_TO_TICKS(10)) == pdTRUE) {
      if (packet->session == session() && !disconnectRequested.load()) {
        packet->attempted = true;
        packet->sent = client.publish(packet->topic.c_str(), packet->payload.c_str(), true);
        if (!packet->sent) {
          close();  // A short write can leave a partial MQTT frame on the stream.
        }
      }
      // The main loop holds one credit until it collects this result, so the queue always has room.
      xQueueSend(completed, &packet, 0);
    }
  }
}

MqttWorker::ConnectionResult MqttWorker::connect(bool resolveSyslog) {
  ConnectionResult result;
  const uint32_t started = millis();
  IPAddress address;
  if (resolveSyslog && syslogHostname.length() && WiFi.hostByName(syslogHostname.c_str(), address)) {
    result.details.syslogIP = static_cast<uint32_t>(address);
  }
  address = IPAddress();
  if (!disconnectRequested.load() && WiFi.hostByName(broker.hostname, address) && static_cast<uint32_t>(address)) {
    result.details.brokerResolved = true;
    result.details.brokerIP = static_cast<uint32_t>(address);
    client.setServer(address, broker.port);
    result.details.connected = client.connect(deviceId.c_str(), broker.user, broker.password, availabilityTopic.c_str(), 0, true, "offline");
    if (result.details.connected) {
      for (const String& topic : subscriptions) {
        if (topic.length() && !client.subscribe(topic.c_str())) {
          result.details.connected = false;
          break;
        }
      }
    }
  }
  result.details.mqttState = client.state();
  if (result.details.connected && !disconnectRequested.load()) {
    if (++lastSession == 0) {
      ++lastSession;
    }
    result.session = lastSession;
    connectedSession.store(result.session);
  } else {
    result.details.connected = false;
    close();
  }
  result.details.elapsed = millis() - started;
  return result;
}

void MqttWorker::close() {
  connectedSession.store(0);
  socket.stop();
}

void MqttWorker::receive(char* topic, const uint8_t* payload, unsigned int length) {
  if (!session() || disconnectRequested.load() || !uxQueueSpacesAvailable(incoming)) {
    return;
  }
  auto* command = new (std::nothrow) Command{session(), topic, String()};
  if (!command) {
    return;
  }
  if (command->topic.length() != std::strlen(topic) || (length && !command->payload.concat(reinterpret_cast<const char*>(payload), length)) ||
      xQueueSend(incoming, &command, 0) != pdTRUE) {
    delete command;
  }
}
