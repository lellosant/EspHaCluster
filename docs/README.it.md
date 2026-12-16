<div align="center">

# EspHaCluster

**Cluster Mesh ESP-NOW ad Alta Affidabilità e Singolo Gateway Leader Wi-Fi/MQTT per Home Assistant**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](#hardware-supportato)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · **Italiano** · [Español](README.es.md) · [Deutsch](README.de.md) · [Français](README.fr.md) · [简体中文](README.zh-CN.md) · [Português](README.pt.md)

</div>

---

## Panoramica Tecnica

Nelle installazioni domotiche, agricole o industriali basate su microcontrollori Espressif (`ESP32`, `ESP32-C3`, `ESP32-S3`, `ESP8266`) e **Home Assistant**, l'uso del Wi-Fi tradizionale presenta tre limiti strutturali:

1. **Saturazione dell'Access Point domestico**: oltre 20–40 client Wi-Fi associati contemporaneamente degradano drasticamente la stabilità dei router consumer.
2. **Consumo energetico proibitivo a batteria**: l'handshake WPA2 + DHCP + TCP/MQTT richiede `2.500–6.000 ms` a `80–180 mA`, esaurendo le batterie in poche settimane.
3. **Fragilità dei ponti ESP-NOW singoli**: le soluzioni ESP-NOW artigianali dipendono da un unico gateway fisso (*Single Point of Failure*), non autenticano i pacchetti broadcast, hanno il limite hardware di 6 peer cifrati su ESP8266 e non possono inviare comandi ai sensori in Deep Sleep.

**`EspHaCluster`** risolve tutti e tre i problemi tramite un protocollo Layer-2 deterministico e cifrato end-to-end che non richiede alcun modulo radio aggiuntivo:

- **Un Solo Client Connesso al Router**: tra tutti i Gateway alimentati a rete elettrica, **esattamente un Leader eletto** (quello con il segnale più stabile) si associa al Router Wi-Fi e al broker MQTT di Home Assistant.
- **Failover Automatico in ~4 Secondi**: tutti gli altri Gateway restano scollegati dal Router (`0` carico Wi-Fi) monitorando il Leader via ESP-NOW. Se il Leader perde corrente o connessione MQTT, il **secondo Gateway più stabile** subentra automaticamente in circa 4 secondi.
- **Ripetitori Multi-Hop Senza Wi-Fi**: i Gateway installati a centinaia di metri fuori dalla portata del Wi-Fi (`wifiSsid = ""`) individuano da soli il canale ESP-NOW del cluster, rilanciano il traffico fino a 3 salti ed espongono i propri attuatori e sensori su Home Assistant.
- **Autonomia di 2,5–3+ Anni a Batteria**: i nodi in Deep Sleep completano trasmissione cifrata e ricezione di comandi in coda in **`18–28 ms`** grazie al caching del canale in memoria RTC e alla **Mailbox Comandi** incapsulata nell'ACK da `2 ms`.

---

## Architettura del Protocollo

```mermaid
flowchart LR
    subgraph LAN["Rete Locale IP"]
        HA["Home Assistant\nBroker MQTT"] <--> AP["Router Wi-Fi\n(1 solo client associato)"]
    end

    subgraph Cluster["Dominio Layer-2 EspHaCluster (RFC 8439 ChaCha20-Poly1305)"]
        AP <== "802.11 STA + MQTT\n[LEADER ELETTO]" ==> GW1["Gateway A (Garage)\nRSSI: -56 dBm | Score: 522"]
        AP -. "Standby Non Associato\n[FOLLOWER / RELAY]" .- GW2["Gateway B (Pollaio)\nRSSI: -73 dBm | Score: 386"]

        GW1 <== "Trunk ESP-NOW" ==> GW2
        GW2 <== "Multi-Hop" ==> GW3["Gateway C (Stalla a 250m)\nSenza Wi-Fi | Score: 0"]

        L1["Sensore Batteria 01 (ESP8266)\nDeep Sleep | 22 ms TX+ACK"] -- "ESP-NOW" --> GW3
        L2["Sensore Batteria 02 (ESP32-C3)\nDeep Sleep | 20 ms TX+ACK"] -- "ESP-NOW" --> GW2
    end
```

### Elezione Deterministica del Leader e Sicurezza RFC 8439

1. **Valutazione RF Senza Associazione**: i Gateway Follower misurano RSSI medio ($\text{RSSI}_{\text{EMA}}$) e variabilità ($\sigma_{\text{RSSI}}$) tramite una scansione mirata da `110 ms` sull'SSID senza mai connettersi al Router, aggiungendo un bonus di isteresi (`+50 punti` ≈ `6 dBm`) al Leader attivo per impedire oscillazioni (*flapping*).
2. **Crittografia Autenticata IETF RFC 8439**: ogni frame (`<= 250 byte`) è protetto da **`ChaCha20-Poly1305` a 256 bit con tag di autenticazione completo a 128 bit (`16 byte`)** e verificato all'avvio tramite il vettore di test ufficiale RFC 8439 §2.8.2.
3. **Relay Multi-Hop Zero-Trust**: i campi `TTL` e `hopCount` vengono normalizzati nel calcolo dell'AAD, consentendo ai Gateway ripetitori intermedi di inoltrare i pacchetti senza conoscere la chiave privata `NODE_KEY` a 256 bit del sensore.

---

## Installazione

### PlatformIO (`platformio.ini`)

```ini
[env:esp32]
platform = espressif32          ; Oppure espressif8266 (es. board = d1_mini)
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    https://github.com/lellosant/EspHaCluster.git
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE o Copia Locale
Scarica l'archivio `.ZIP` del repository e importalo da **Sketch → Include Library → Add .ZIP Library...** (installando `PubSubClient` dal Library Manager), oppure copia la cartella `EspHaCluster` in `lib/EspHaCluster`.

---

## Esempi di Integrazione

### 1. Gateway Auto-Eleggente con Failover (`CLUSTER_ROLE_GATEWAY`)

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster cluster;
uint8_t entTemp, entRele;

void onReleCmd(uint8_t idx, const char* key, int32_t val) {
    digitalWrite(26, val ? HIGH : LOW);
    cluster.setSwitchState(entRele, val != 0);
    cluster.pushCompactTelemetry(false, false);
}

void setup() {
    pinMode(26, OUTPUT);
    ClusterConfig cfg;
    cfg.nodeName          = "Gateway Garage";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ChiaveSegretaCasualeMoltoLunga2026!";
    cfg.wifiSsid          = "TUO_WIFI_SSID";
    cfg.wifiPassword      = "TUA_WIFI_PASSWORD";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp = cluster.addSensor("temp", "Temperatura Garage", "temperature", "°C");
    entRele = cluster.addSwitch("luce", "Luce Garage", onReleCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool init = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 21.4f);
        cluster.pushCompactTelemetry(!init, false);
        init = true;
    }
    delay(15);
}
```

### 2. Gateway Ripetitore Senza Wi-Fi (`wifiSsid = ""`)
Per installazioni fuori copertura Wi-Fi, lascia `cfg.wifiSsid = ""` e `cfg.mqttHost = ""`: il nodo imposta `Score = 0`, scopre automaticamente il canale ESP-NOW degli altri Gateway e funge da ripetitore Multi-Hop e centralina I/O remota.

### 3. Sensore a Batteria in Deep Sleep (`CLUSTER_ROLE_BATTERY_LEAF`)
> **Nota Hardware ESP8266**: collega `D0` (`GPIO16`) a `RST` per il risveglio dal Deep Sleep (non necessario su ESP32). Alimenta direttamente il pin `3V3` con una cella `LiFePO4 3.2V` per superare i 2,5–3 anni di durata.

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
RTC_DATA_ATTR int16_t intervalloMin = 10;
uint8_t entTemp, entInt;

void onIntervalloHa(uint8_t idx, const char* key, int32_t val) {
    if (val >= 1 && val <= 240) intervalloMin = static_cast<int16_t>(val);
}

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Sensore Vigneto";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ChiaveSegretaCasualeMoltoLunga2026!";

    entTemp = leaf.addSensor("temp", "Temperatura Suolo", "temperature", "°C");
    entInt  = leaf.addNumber("int_m", "Intervallo Invio", 1, 240, "min", onIntervalloHa);

    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 18.2f);
    leaf.setNumberValue(entInt, intervalloMin);
    leaf.setBatteryStatus(96, 3310);

    leaf.sendTelemetryAndDeepSleep(static_cast<uint32_t>(intervalloMin) * 60UL);
}

void loop() {}
```

---

## Controllo Cluster, Pairing 60s e Revoca su Home Assistant

Il Leader genera automaticamente in Home Assistant il dispositivo supervisore **`Cluster Gateway ESP-NOW`**:
- **Abilita Pairing Nuovi Nodi (60s)**: apre una finestra temporizzata durante la quale i nuovi sensori ricevono una chiave esclusiva a 256 bit generata via hardware TRNG, replicata istantaneamente nella Whitelist di tutti i Gateway Standby.
- **Revoca Nodo (ID Hex 8 cifre)**: inserendo l'ID esadecimale di un nodo smarrito o manomesso, tutti i Gateway del cluster lo mettono permanentemente in blacklist senza dover riprogrammare alcun dispositivo.

---

## Licenza (Dual-License: GNU GPLv3 / Commerciale)

**`EspHaCluster`** è Copyright © 2026 **[lellosant](https://github.com/lellosant)** ed è distribuito con modello a **Doppia Licenza**:

1. **Licenza Open-Source (`GNU GPLv3`)**: gratuita per uso personale, accademico, maker e progetti open-source secondo i termini della [GNU General Public License v3.0](../LICENSE). Qualsiasi dispositivo o firmware distribuito sotto questa licenza deve rilasciare integralmente il proprio codice sorgente e consentire la modifica del firmware da parte dell'utente finale (GPLv3 Sezione 6).
2. **Licenza Commerciale / OEM**: le aziende, i produttori hardware e gli integratori che desiderano includere `EspHaCluster` in **prodotti commerciali proprietari a codice chiuso** (senza obbligo di divulgazione del proprio codice sorgente) devono acquisire una Licenza Commerciale dedicata contattando direttamente **[@lellosant](https://github.com/lellosant)**.
