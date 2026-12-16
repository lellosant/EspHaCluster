<div align="center">

# EspHaCluster

**Hochverfügbares ESP-NOW-Mesh & Single-Leader Wi-Fi/MQTT-Bridge für Home Assistant**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](../README.md#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · [Italiano](README.it.md) · [Español](README.es.md) · **Deutsch** · [Français](README.fr.md) · [简体中文](README.zh-CN.md) · [Português](README.pt.md)

</div>

---

## Technischer Überblick

**`EspHaCluster`** ist ein deterministisches, Ende-zu-Ende-verschlüsseltes Layer-2-Clusterprotokoll für **ESP32** (`ESP32`, `ESP32-C3`, `ESP32-S3`) und **ESP8266**, das für den nahtlosen Betrieb mit **Home Assistant (MQTT Auto-Discovery)** ohne zusätzliche Funkmodule entwickelt wurde:

- **Nur ein einziger WLAN-Client am Router**: Aus beliebig vielen netzbetriebenen Gateways verbindet sich **ausschließlich der gewählte Leader** (das Gateway mit der höchsten Signalstabilität und dem geringsten Jitter) mit dem WLAN-Router und dem MQTT-Broker.
- **Automatisches Failover in ~4 Sekunden**: Alle weiteren Gateways bleiben vom WLAN-Router getrennt (`0` Last auf dem Heimrouter) und arbeiten als verschlüsselte ESP-NOW-Repeater. Fällt der Leader aus oder verliert die MQTT-Verbindung, übernimmt das **zweitstabilste Gateway** innerhalb von ca. 4 Sekunden nahtlos die Führung.
- **WLAN-lose Multi-Hop-Repeater (`wifiSsid = ""`)**: Gateways in Scheunen, Gewächshäusern oder Außenbereichen außerhalb der WLAN-Reichweite ermitteln automatisch den ESP-NOW-Funkkanal, leiten Pakete über bis zu 3 Hops weiter und stellen eigene Relais/Sensoren in Home Assistant bereit.
- **2,5–3+ Jahre Batterielaufzeit (`~22 ms` Wachzeit)**: Batteriebetriebene Sensoren speichern Funkkanal und Anti-Replay-Zähler im verschleißfreien RTC-RAM, senden ein einzelnes verschlüsseltes Paket und empfangen ausstehende Home-Assistant-Befehle direkt im `2 ms` `ACK`-Paket (*Sleeping-Node Mailbox*).
- **Kryptografie nach IETF RFC 8439**: Authentifizierte **`ChaCha20-Poly1305` (256-Bit-Schlüssel, ungekürzter 128-Bit-Tag)** für Unicast- und Broadcast-Frames — ohne das Hardware-Limit von 6 verschlüsselten Peers beim ESP8266.

---

## Installation

### PlatformIO (`platformio.ini`)

```ini
[env:esp32]
platform = espressif32          ; Oder espressif8266 (z. B. board = d1_mini)
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    https://github.com/lellosant/EspHaCluster.git
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE / Lokale Einbindung
Laden Sie das Repository als `.ZIP`-Archiv herunter (**Sketch → Bibliothek einbinden → .ZIP-Bibliothek hinzufügen...**, zusammen mit `PubSubClient`) oder kopieren Sie den Ordner `EspHaCluster` direkt nach `lib/EspHaCluster`.

---

## Schnellstart

### 1. Redundantes Auto-Failover-Gateway (`CLUSTER_ROLE_GATEWAY`)

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster cluster;
uint8_t entTemp, entRelay;

void onRelayCmd(uint8_t idx, const char* key, int32_t val) {
    digitalWrite(26, val ? HIGH : LOW);
    cluster.setSwitchState(entRelay, val != 0);
    cluster.pushCompactTelemetry(false, false);
}

void setup() {
    pinMode(26, OUTPUT);
    ClusterConfig cfg;
    cfg.nodeName          = "Gateway Garage";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "StarkerGeheimerNetzwerkschluessel!";
    cfg.wifiSsid          = "DEIN_WLAN_SSID";
    cfg.wifiPassword      = "DEIN_WLAN_PASSWORT";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Temperatur Garage", "temperature", "°C");
    entRelay = cluster.addSwitch("licht", "Garagenlicht", onRelayCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 20.8f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

*(Für ein **WLAN-loses Multi-Hop-Repeater-Gateway** außerhalb der Router-Reichweite lassen Sie `cfg.wifiSsid = ""` und `cfg.mqttHost = ""` einfach leer).*

### 2. Ultra-Low-Power-Batteriesensor (`CLUSTER_ROLE_BATTERY_LEAF`)
> **ESP8266-Hardwarehinweis**: Verbinden Sie `D0` (`GPIO16`) mit `RST` für den Deep-Sleep-Wakeup. Beim `ESP32` ist keine Brücke erforderlich.

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
uint8_t entTemp;

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Gartensensor";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "StarkerGeheimerNetzwerkschluessel!";

    entTemp = leaf.addSensor("temp", "Bodentemperatur", "temperature", "°C");
    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 18.4f);
    leaf.setBatteryStatus(96, 3310);
    leaf.sendTelemetryAndDeepSleep(600); // ~22 ms aktiv -> 10 Minuten Deep Sleep
}

void loop() {}
```

---

## 60-Sekunden-Pairing & Knotenwiderruf in Home Assistant

Der aktive Leader erstellt automatisch das Supervisor-Gerät **`Cluster Gateway ESP-NOW`** in Home Assistant:
- **60s Sicheres Pairing**: Öffnet ein 60-Sekunden-Zeitfenster, in dem neuen Batteriesensoren ein individueller, per Hardware-Zufallsgenerator erzeugter 256-Bit-Schlüssel (`NODE_KEY`) zugewiesen und auf alle Standby-Gateways repliziert wird.
- **Sofortiger Knotenwiderruf (Node Revocation)**: Durch Eingabe der 8-stelligen Hex-ID eines gestohlenen oder verlorenen Knotens wird dieser sofort auf allen Gateways im Cluster dauerhaft gesperrt.

---

## Lizenzierung (Doppellizenz: GNU GPLv3 / Kommerziell)

**`EspHaCluster`** ist Copyright © 2026 **[lellosant](https://github.com/lellosant)** und wird unter einem **Dual-Licensing-Modell** bereitgestellt:
1. **Open-Source-Lizenz (`GNU GPLv3`)**: Kostenlos für private, akademische, Maker- und Open-Source-Projekte gemäß der [GNU General Public License v3.0](../LICENSE).
2. **Kommerzielle / OEM-Lizenz**: Unternehmen und Hardwarehersteller, die `EspHaCluster` in **proprietäre, geschlossene kommerzielle Produkte** (ohne GPLv3-Quelltextoffenlegungspflicht) integrieren möchten, benötigen eine separate kommerzielle Lizenz. Kontakt: **[@lellosant](https://github.com/lellosant)**.
