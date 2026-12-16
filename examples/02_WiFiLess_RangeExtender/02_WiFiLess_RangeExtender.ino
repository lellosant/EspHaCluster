/**
 * 02_WiFiLess_RangeExtender.ino — Off-Grid Multi-Hop Relay Gateway WITHOUT Wi-Fi (ESP32 & ESP8266)
 *
 * Place this board 100-300m away (barn, well, greenhouse, gate) where your home Wi-Fi Router
 * DOES NOT REACH AT ALL!
 * - Leave `wifiSsid` and `mqttHost` empty ("").
 * - Automatically scans ESP-NOW channels 1..13 to find your other Gateways.
 * - Never attempts to become a Wi-Fi Leader (Score = 0).
 * - Relays encrypted packets from even more distant battery sensors AND exposes its own
 *   local relays/sensors on Home Assistant via Multi-Hop ESP-NOW!
 */

#include <Arduino.h>
#include <EspHaCluster.h>

using namespace esphacluster;

EspHaCluster repeater;

#if defined(ESP32)
static const int PIN_PUMP_RELAY = 25;
#else
static const int PIN_PUMP_RELAY = D1;
#endif

uint8_t entPump;
uint8_t entWaterOk;
uint32_t lastUpdateMs = 0;
bool schemaSent = false;

void onPumpCommand(uint8_t entityIndex, const char* key, int32_t value) {
    (void)entityIndex;
    (void)key;
    bool on = (value != 0);
    digitalWrite(PIN_PUMP_RELAY, on ? HIGH : LOW);
    repeater.setSwitchState(entPump, on);
    repeater.pushCompactTelemetry(false, false);
}

void setup() {
    Serial.begin(115200);
    pinMode(PIN_PUMP_RELAY, OUTPUT);
    digitalWrite(PIN_PUMP_RELAY, LOW);

    ClusterConfig cfg;
    cfg.nodeName          = "Far Barn Extender";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CHANGE_ME_TO_YOUR_SECRET_KEY_256!";

    // NO Wi-Fi credentials needed! Pure ESP-NOW Range Extender + Remote Controller:
    cfg.wifiSsid          = "";
    cfg.mqttHost          = "";

    entPump    = repeater.addSwitch("pump", "Irrigation Pump", onPumpCommand);
    entWaterOk = repeater.addBinarySensor("water_lvl", "Water Tank Low", "problem");

    repeater.begin(cfg);
}

void loop() {
    repeater.loop();

    if (repeater.isHaReachable() && (millis() - lastUpdateMs) >= 30000UL) {
        lastUpdateMs = millis();
        repeater.setBinaryState(entWaterOk, false);
        repeater.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }

    delay(15);
}
