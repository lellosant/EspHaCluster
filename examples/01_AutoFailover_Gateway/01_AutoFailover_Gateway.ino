/**
 * 01_AutoFailover_Gateway.ino — Redundant Auto-Electing Gateway (ESP32 & ESP8266)
 *
 * Flash this onto 2 or more mains-powered ESP32 / ESP8266 boards across your house, garage, or barn.
 * - Each Gateway measures Router Wi-Fi RSSI & jitter WITHOUT associating to the router.
 * - ONLY ONE Gateway (the one with the highest stability score) connects to Wi-Fi + Home Assistant MQTT!
 * - All other Gateways stay disconnected from the Router (0 load on your home router!), acting as
 *   encrypted ESP-NOW Multi-Hop relays and exposing their own sensors/relays to Home Assistant.
 * - Unplug the Leader Gateway: within ~4 seconds, the 2nd most stable Gateway automatically takes over!
 */

#include <Arduino.h>
#include <EspHaCluster.h>

using namespace esphacluster;

EspHaCluster cluster;

#if defined(ESP32)
static const int PIN_RELAY = 26;
#else
static const int PIN_RELAY = D1; // GPIO5 on Wemos D1 Mini (ESP8266)
#endif

uint8_t entTemp;
uint8_t entRelay;
uint32_t lastPublishMs = 0;
bool schemaSent = false;

void onRelayCommand(uint8_t entityIndex, const char* key, int32_t value) {
    (void)entityIndex;
    (void)key;
    bool turnOn = (value != 0);
    digitalWrite(PIN_RELAY, turnOn ? HIGH : LOW);
    cluster.setSwitchState(entRelay, turnOn);
    cluster.pushCompactTelemetry(false, false);
}

void setup() {
    Serial.begin(115200);
    pinMode(PIN_RELAY, OUTPUT);
    digitalWrite(PIN_RELAY, LOW);

    ClusterConfig cfg;
    cfg.nodeName          = "Garage Gateway";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CHANGE_ME_TO_YOUR_SECRET_KEY_256!";

    cfg.wifiSsid          = "YOUR_WIFI_SSID";
    cfg.wifiPassword      = "YOUR_WIFI_PASSWORD";
    cfg.wifiHostname      = "garage-gateway";

    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttPort          = 1883;
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Garage Temperature", "temperature", "°C");
    entRelay = cluster.addSwitch("light", "Garage Light", onRelayCommand);

    cluster.begin(cfg);
}

void loop() {
    cluster.loop();

    if (cluster.isHaReachable() && (millis() - lastPublishMs) >= 30000UL) {
        lastPublishMs = millis();
        cluster.setSensorFloat(entTemp, 21.8f); // Replace with real sensor reading (e.g. BME280 / DS18B20)
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }

    delay(15);
}
