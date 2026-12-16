/**
 * 04_Advanced_CustomMqttTunnel.ino — Transparent Chunked MQTT Tunnel + Remote NTP-over-ESPNOW
 *
 * Ideal when migrating an existing complex Home Assistant MQTT firmware (with dozens of custom JSON
 * entities) into a multi-gateway cluster without rewriting its MQTT payloads!
 * - When this board is LEADER: `publishCustomMqtt()` publishes directly to the MQTT broker.
 * - When another board with better signal is LEADER: this board disconnects from Wi-Fi and
 *   transparently chunks, encrypts, and tunnels all MQTT publishes, commands, and even one-shot
 *   NTP time queries over Multi-Hop ESP-NOW through the active Leader!
 */

#include <Arduino.h>
#include <EspHaCluster.h>

using namespace esphacluster;

EspHaCluster cluster;
uint32_t lastStateMs = 0;

void onCustomCommand(const char* topic, const char* payload) {
    Serial.printf("[TUNNEL CMD] Topic: %s | Payload: %s\n", topic, payload);
}

void onHaDiscoveryNeeded() {
    cluster.publishCustomMqtt(
        "homeassistant/sensor/custom_gate/status/config",
        "{\"uniq_id\":\"cgate_st\",\"name\":\"Gate Status\","
        "\"stat_t\":\"custom_gate/state\",\"val_tpl\":\"{{ value_json.status }}\","
        "\"dev\":{\"ids\":[\"custom_gate_01\"],\"name\":\"Smart Gate\"}}",
        true);
}

void setup() {
    Serial.begin(115200);

    ClusterConfig cfg;
    cfg.nodeName          = "Smart Gate Controller";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CHANGE_ME_TO_YOUR_SECRET_KEY_256!";

    cfg.wifiSsid          = "YOUR_WIFI_SSID";
    cfg.wifiPassword      = "YOUR_WIFI_PASSWORD";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttPort          = 1883;
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    cluster.registerCustomMqttTunnel("custom_gate/cmd/+", "custom_gate/availability",
                                     onCustomCommand, onHaDiscoveryNeeded);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();

    if (cluster.isHaReachable() && (millis() - lastStateMs) >= 20000UL) {
        lastStateMs = millis();
        cluster.publishCustomMqtt("custom_gate/state", "{\"status\":\"READY\"}", true);
    }

    delay(15);
}
