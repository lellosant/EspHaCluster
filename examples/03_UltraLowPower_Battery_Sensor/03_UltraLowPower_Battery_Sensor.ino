/**
 * 03_UltraLowPower_Battery_Sensor.ino — 3-Year Deep Sleep Sensor + ACK Command Mailbox (ESP32 & ESP8266)
 *
 * - First boot: click "Abilita Pairing Nuovi Nodi (60s)" on Home Assistant -> receives a dedicated
 *   256-bit random hardware key (`NODE_KEY`) stored in Flash & synced across all Gateways.
 * - Every wakeup (~22 ms total awake time!):
 *   1. Restores the exact radio channel & anti-replay counter from zero-wear RTC RAM.
 *   2. Transmits 1 single RFC 8439 ChaCha20-Poly1305 encrypted packet.
 *   3. Receives any queued Home Assistant command right inside the 2 ms ACK (Sleeping-Node Mailbox!).
 *   4. Immediately enters Deep Sleep (~10-20 uA).
 *
 * ESP8266 HARDWARE NOTE: Connect `D0` (GPIO16) to `RST` on ESP8266 boards so the RTC timer can wake the MCU.
 */

#include <Arduino.h>
#include <EspHaCluster.h>

using namespace esphacluster;

EspHaCluster leaf;

#if defined(ESP32)
RTC_DATA_ATTR int16_t gWakeIntervalMin = 10;
#else
int16_t gWakeIntervalMin = 10;
#endif

uint8_t entTemp;
uint8_t entDoor;
uint8_t entSleepCfg;

void onWakeIntervalChangedFromHa(uint8_t entityIndex, const char* key, int32_t newMin) {
    (void)entityIndex;
    (void)key;
    if (newMin >= 1 && newMin <= 240) {
        gWakeIntervalMin = static_cast<int16_t>(newMin);
        leaf.setNumberValue(entSleepCfg, gWakeIntervalMin);
    }
}

void setup() {
    Serial.begin(115200);

    ClusterConfig cfg;
    cfg.nodeName          = "Greenhouse Sensor";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CHANGE_ME_TO_YOUR_SECRET_KEY_256!";

    entTemp     = leaf.addSensor("temp", "Temperature", "temperature", "°C");
    entDoor     = leaf.addBinarySensor("door", "Greenhouse Door", "door");
    entSleepCfg = leaf.addNumber("interval", "Wakeup Interval", 1, 240, "min", onWakeIntervalChangedFromHa);

    leaf.begin(cfg);

    // Populate your real sensor readings here:
    leaf.setSensorFloat(entTemp, 19.6f);
    leaf.setBinaryState(entDoor, false);
    leaf.setNumberValue(entSleepCfg, gWakeIntervalMin);
    leaf.setBatteryStatus(94, 3300); // 94%, 3300 mV (LiFePO4 cell)

    // Transmits encrypted telemetry, collects any waiting HA command in the ACK, and enters Deep Sleep!
    leaf.sendTelemetryAndDeepSleep(static_cast<uint32_t>(gWakeIntervalMin) * 60UL);
}

void loop() {}
