#pragma once

#include <cstdio>

#include "mqtt_client.h"
#include "printsphere/command_tracker.hpp"

namespace printsphere {

// LAN and the Cloud bridge use identical printer commands and QoS.
inline bool publish_mqtt_command(esp_mqtt_client_handle_t client, const std::string& topic,
                                 const PrinterCommand& request, uint32_t sequence,
                                 PrinterModel model) {
  char payload[192];
  if (request.light) {
    auto led = [&](const char* node, uint32_t id) {
      std::snprintf(payload, sizeof(payload),
                    "{\"system\":{\"sequence_id\":\"%u\",\"command\":\"ledctrl\","
                    "\"led_node\":\"%s\",\"led_mode\":\"%s\"}}",
                    static_cast<unsigned>(id), node, *request.light ? "on" : "off");
      return esp_mqtt_client_publish(client, topic.c_str(), payload, 0, 0, 0) >= 0;
    };
    return led("chamber_light", sequence) &&
           (!printer_model_has_secondary_chamber_light(model) || led("chamber_light2", sequence + 1));
  }
  const char* token = mqtt_command_token(request.action);
  if (!token || !*token) return false;
  std::snprintf(payload, sizeof(payload),
                "{\"print\":{\"sequence_id\":\"%u\",\"command\":\"%s\",\"param\":\"\"}}",
                static_cast<unsigned>(sequence), token);
  return esp_mqtt_client_publish(client, topic.c_str(), payload, 0, 1, 0) >= 0;
}

}  // namespace printsphere
