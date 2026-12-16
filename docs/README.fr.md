<div align="center">

# EspHaCluster

**Cluster Mesh ESP-NOW Haute Disponibilité & Passerelle Wi-Fi/MQTT à Leader Unique pour Home Assistant**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](../README.md#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · [Italiano](README.it.md) · [Español](README.es.md) · [Deutsch](README.de.md) · **Français** · [简体中文](README.zh-CN.md) · [Português](README.pt.md)

</div>

---

## Présentation Technique

**`EspHaCluster`** est un protocole de clustering Couche 2 déterministe et chiffré de bout en bout pour microcontrôleurs **ESP32** (`ESP32`, `ESP32-C3`, `ESP32-S3`) et **ESP8266**, conçu pour s'intégrer nativement à **Home Assistant (MQTT Auto-Discovery)** sans matériel radio supplémentaire :

- **Un Seul Client Connecté au Routeur Wi-Fi** : Parmi plusieurs passerelles alimentées sur secteur, **seul le Leader élu** (celui disposant du meilleur RSSI moyen et de la plus faible gigue vers le routeur) maintient une connexion Wi-Fi STA et MQTT active.
- **Basculement Automatique (*Failover*) en ~4 Secondes** : Les autres passerelles restent déconnectées du routeur (`0` charge sur le point d'accès) tout en agissant comme répéteurs ESP-NOW. En cas de coupure secteur ou de perte MQTT du Leader, la **deuxième passerelle la plus stable** prend automatiquement le relais en environ 4 secondes.
- **Répéteurs Multi-Sauts Sans Wi-Fi (`wifiSsid = ""`)** : Déployez des passerelles à plusieurs centaines de mètres hors de portée du Wi-Fi ; elles détectent automatiquement le canal radio ESP-NOW du cluster, relaient le trafic jusqu'à 3 sauts et exposent leurs propres relais et capteurs dans Home Assistant.
- **Autonomie Batterie de 2,5 à 3+ Ans (`~22 ms` d'éveil)** : Les capteurs en Deep Sleep conservent le canal radio et le compteur anti-rejeu en mémoire RTC, transmettent une trame unique chiffrée et récupèrent les commandes en attente depuis Home Assistant directement dans l'`ACK` de `2 ms` (*Boîte aux lettres pour nœuds endormis*).
- **Sécurité Cryptographique IETF RFC 8439** : Chiffrement authentifié **`ChaCha20-Poly1305` 256 bits avec tag complet de 128 bits** sur les trames Unicast et Broadcast, sans la limite matérielle de 6 pairs chiffrés de l'ESP8266.

---

## Installation

### PlatformIO (`platformio.ini`)

```ini
[env:esp32]
platform = espressif32          ; Ou espressif8266 (ex. board = d1_mini)
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    https://github.com/lellosant/EspHaCluster.git
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE
Téléchargez le dépôt au format `.ZIP` (**Croquis → Inclure une bibliothèque → Ajouter la bibliothèque .ZIP...**, avec `PubSubClient`), ou copiez le dossier `EspHaCluster` dans `lib/EspHaCluster`.

---

## Démarrage Rapide

### 1. Passerelle Redondante Auto-Failover (`CLUSTER_ROLE_GATEWAY`)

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
    cfg.nodeName          = "Passerelle Garage";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CleSecreteRobusteDuCluster256!";
    cfg.wifiSsid          = "VOTRE_WIFI_SSID";
    cfg.wifiPassword      = "VOTRE_MOT_DE_PASSE";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Température Garage", "temperature", "°C");
    entRelay = cluster.addSwitch("lumiere", "Éclairage Garage", onRelayCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 21.2f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

*(Pour un **Répéteur Multi-Sauts Sans Wi-Fi**, laissez simplement `cfg.wifiSsid = ""` et `cfg.mqttHost = ""`).*

### 2. Capteur sur Batterie Ultra-Basse Consommation (`CLUSTER_ROLE_BATTERY_LEAF`)
> **Note matérielle ESP8266** : Reliez `D0` (`GPIO16`) à `RST` pour le réveil Deep Sleep (aucun fil requis sur `ESP32`).

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
uint8_t entTemp;

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Capteur Serre";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "CleSecreteRobusteDuCluster256!";

    entTemp = leaf.addSensor("temp", "Température", "temperature", "°C");
    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 19.1f);
    leaf.setBatteryStatus(95, 3300);
    leaf.sendTelemetryAndDeepSleep(600); // Éveillé ~22 ms -> veille 10 minutes
}

void loop() {}
```

---

## Appairage (60 s) et Révocation depuis Home Assistant

Le Leader provisionne automatiquement l'appareil superviseur **`Cluster Gateway ESP-NOW`** dans Home Assistant, permettant d'ouvrir une fenêtre d'appairage sécurisée de **60 secondes** (attribution d'une clé matérielle unique 256 bits) et de **révoquer instantanément** tout identifiant hexadécimal d'un capteur perdu ou volé sur l'ensemble des passerelles.

---

## Licence (Double Licence : GNU GPLv3 / Commerciale)

**`EspHaCluster`** est Copyright © 2026 **[lellosant](https://github.com/lellosant)** et distribué sous **Double Licence** :
1. **Licence Open-Source (`GNU GPLv3`)** : gratuite pour les projets personnels, académiques, makers et open-source selon les termes de la [GNU General Public License v3.0](../LICENSE).
2. **Licence Commerciale / OEM** : les entreprises et fabricants souhaitant intégrer `EspHaCluster` dans des **produits commerciaux propriétaires à code fermé** doivent acquérir une Licence Commerciale auprès de **[@lellosant](https://github.com/lellosant)**.
