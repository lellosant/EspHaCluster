<div align="center">

# EspHaCluster

**Connect dozens of ESP32/ESP8266 sensors to Home Assistant using just 1 Wi-Fi slot.**
*High-Availability ESP-NOW Mesh & Single-Leader Wi-Fi/MQTT Bridge with ChaCha20-Poly1305 Security*

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/lellosant/EspHaCluster?color=0066cc)](https://github.com/lellosant/EspHaCluster/releases)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](#licensing)
[![GitHub Stars](https://img.shields.io/github/stars/lellosant/EspHaCluster?style=social)](https://github.com/lellosant/EspHaCluster/stargazers)

**English** · [Italiano](docs/README.it.md) · [Español](docs/README.es.md) · [Deutsch](docs/README.de.md) · [Français](docs/README.fr.md) · [简体中文](docs/README.zh-CN.md) · [Português](docs/README.pt.md)

</div>



<details>
<summary><strong>Table of Contents</strong></summary>

- [Overview](#overview)
- [Engineering Comparison](#engineering-comparison)
- [Installation](#installation)
- [Quick Start & Usage](#quick-start--usage)
  - [A. Redundant Auto-Failover Gateway](#a-redundant-auto-failover-gateway)
  - [B. Air-Gapped / Wi-Fi-less Multi-Hop Range Extender](#b-air-gapped--wi-fi-less-multi-hop-range-extender)
  - [C. Ultra-Low-Power Battery Leaf Node](#c-ultra-low-power-battery-leaf-node)
  - [D. Transparent Chunked MQTT & Remote NTP Tunnel](#d-transparent-chunked-mqtt--remote-ntp-tunnel-with-cumulative-retry--auto-rediscovery)
- [Home Assistant Control Plane](#home-assistant-control-plane)
- [System Architecture & Protocol Deep Dive](#system-architecture--protocol-deep-dive)
  - [1. Zero-Association RF Scoring & Leader Election](#1-zero-association-rf-scoring--leader-election)
  - [2. Failover State Machine, Adaptive Zone Leader & Split-Brain Prevention](#2-failover-state-machine-adaptive-zone-leader--split-brain-prevention)
  - [3. Wire Format & End-to-End RFC 8439 Security](#3-wire-format--end-to-end-rfc-8439-security)
  - [4. RTC-Cached Deep Sleep & Piggybacked ACK Mailbox](#4-rtc-cached-deep-sleep--piggybacked-ack-mailbox)
- [API Specification](#api-specification)
- [Supported Hardware](#supported-hardware)
- [Licensing](#licensing)

</details>

---

![EspHaCluster Overview](images/overview.jpg)

## Overview

Deploying large fleets of Espressif microcontrollers (`ESP32`, `ESP32-C3`, `ESP32-S3`, `ESP8266`) in residential, agricultural, or light-industrial Home Assistant installations exposes three fundamental bottlenecks of standard Wi-Fi (`802.11` STA):

1. **Access Point Client & Airtime Exhaustion**: Consumer and ISP routers degrade severely when maintaining 20–50 concurrent WPA2 associations, ARP tables, and keep-alive beacons.
2. **WPA2/DHCP Energy Overhead**: Establishing a Wi-Fi + TCP + MQTT session requires `2,500–6,000 ms` at `80–180 mA`, limiting battery-operated sensors to weeks of runtime.
3. **Single-Gateway Fragility in Raw ESP-NOW**: Traditional ESP-NOW-to-MQTT bridges rely on a single hardcoded gateway (a single point of failure), lack broadcast authentication, cap encrypted peers to 6 on ESP8266 hardware, and cannot deliver downlink commands to sleeping sensors.

**`EspHaCluster`** solves all three with a deterministic, zero-extra-hardware Layer-2 clustering protocol on top of raw `802.11` ESP-NOW frames:

- **Adaptive Zone Leader (Smart Wi-Fi vs. ESP-NOW Routing)**: Gateways in the same RF zone (`Peer Link Quality ≥ 75%`, direct 1-hop) consolidate onto **strictly one elected Leader** (`0` redundant router load). If two gateways are separated by thick walls or long outdoor spans (`Peer Link Quality < 50%` or Multi-Hop) while enjoying strong local Wi-Fi (`RSSI ≥ -80 dBm`), each automatically operates as an independent **Zone Leader** on direct Wi-Fi + MQTT (with a 10-minute anti-flapping hold) while serving nearby battery/air-gapped nodes.
- **Resilient Long-Range Failover**: Standby gateways remain unassociated from the Wi-Fi Access Point (`0` router load) while continuously auditing their Zone Leader (`10 s` loss-tolerant heartbeat window, `45 s` Leader Wi-Fi/MQTT grace window, and ESP8266 hidden-AP baseband RX keep-alive).
- **Air-Gapped Multi-Hop Extenders**: Gateways deployed far beyond Wi-Fi coverage (`wifiSsid = ""`) automatically lock onto the cluster's radio channel, relay multi-hop traffic up to 3 hops, and expose local actuators/sensors to Home Assistant.
- **Multi-Year Battery Autonomy**: Deep-sleep leaf nodes complete full encrypted telemetry transmission and bidirectional command retrieval in **`18–28 ms`**, achieving **2.5–3+ years** on a single `1500 mAh LiFePO4` cell.

<!--
SUGGERIMENTO: appena carichi uno screenshot della pagina dispositivo in Home Assistant
(es. in docs/ha-control-plane.png), decommenta la riga qui sotto!
![EspHaCluster in Home Assistant](docs/ha-control-plane.png)
-->

---

## Engineering Comparison

| Metric / Capability | Standard Wi-Fi STA *(ESPHome / Tasmota)* | Raw ESP-NOW *(Single Bridge)* | SoftAP Mesh *(`painlessMesh`)* | **`EspHaCluster`** |
| :--- | :--- | :--- | :--- | :--- |
| **Active Wi-Fi Router Associations** | $N$ *(scales linearly)* | $1$ | $N$ virtual APs | **$1$ *(constant $O(1)$)*** |
| **Gateway High-Availability** | Independent | None *(SPOF)* | Self-healing | **Deterministic Leader Failover (~4 s)** |
| **Off-Grid Relay Gateways (No Wi-Fi)** | Unsupported | Unsupported | Supported | **Native Multi-Hop (up to 3 hops)** |
| **Leaf Awake Duration per Cycle** | `2,500 – 5,500 ms` | `15 – 25 ms` | Continuous (`>70 mA`) | **`18 – 28 ms` (RTC-cached channel)** |
| **Downlink Commands to Sleeping Nodes** | Retained MQTT (slow) | Unsupported | N/A | **2 ms Piggybacked `PKT_ACK_MAILBOX`** |
| **Cryptographic Primitive** | WPA2-PSK | CCMP *(Unicast only)* | Optional basic | **RFC 8439 `ChaCha20-Poly1305` (256-bit)** |
| **Max Authenticated Peers** | Router limit (~32) | **6** *(ESP8266) / 17 (ESP32)* | RAM-bound | **Unlimited *(stateless AEAD + NVS Whitelist)*** |
| **Broadcast Frame Authentication** | WPA2 GTK | **Unencrypted / Forgeable** | Shared key | **Full 128-bit Poly1305 Tag + Anti-Replay** |
| **Node Provisioning & Revocation** | Per-device reflash | Manual MAC hardcoding | Shared SSID/pass | **60 s HA Pairing Window + Instant Hex Ban** |

---

## Installation

### PlatformIO (Recommended)

Add to your `platformio.ini`:

```ini
[env:esp32]
platform = espressif32          ; Or espressif8266 (e.g. board = d1_mini)
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    [https://github.com/lellosant/EspHaCluster.git](https://github.com/lellosant/EspHaCluster.git)
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE / Portable Vendor Copy

1. Download this repository as a `.ZIP` archive and select **Sketch → Include Library → Add .ZIP Library...** in Arduino IDE (install `PubSubClient` via Library Manager), **or**
2. Copy the `EspHaCluster` directory directly into your project's `lib/EspHaCluster` folder.

---

## Quick Start & Usage

### A. Redundant Auto-Failover Gateway

Deploy on two or more mains-powered boards. Only the gateway with the cleanest router link connects to Wi-Fi; all others stand by on ESP-NOW.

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
    Serial.begin(115200);
    pinMode(26, OUTPUT);

    ClusterConfig cfg;
    cfg.nodeName          = "Garage Gateway";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ReplaceWithStrongRandomSecretKey!";
    cfg.wifiSsid          = "YOUR_ROUTER_SSID";
    cfg.wifiPassword      = "YOUR_ROUTER_PASSWORD";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttPort          = 1883;
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Garage Temperature", "temperature", "°C");
    entRelay = cluster.addSwitch("relay", "Garage Floodlight", onRelayCmd);

    cluster.begin(cfg);
}

void loop() {
    cluster.loop();

    static uint32_t lastMs = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && (millis() - lastMs >= 30000UL)) {
        lastMs = millis();
        cluster.setSensorFloat(entTemp, 21.4f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

### B. Air-Gapped / Wi-Fi-less Multi-Hop Range Extender

Leave `wifiSsid` and `mqttHost` empty to deploy a mains-powered repeater and actuator node hundreds of meters beyond router coverage:

```cpp
ClusterConfig cfg;
cfg.nodeName          = "North Field Repeater";
cfg.role              = CLUSTER_ROLE_GATEWAY;
cfg.networkId         = 0x42;
cfg.installPassphrase = "ReplaceWithStrongRandomSecretKey!";
cfg.wifiSsid          = "";   // Disables Wi-Fi STA candidacy (Score = 0)
cfg.mqttHost          = "";   // Auto-discovers cluster ESP-NOW channel 1..13
```

### C. Ultra-Low-Power Battery Leaf Node

> **Hardware Note for ESP8266**: Connect `D0` (`GPIO16`) to `RST` to enable RTC timer wakeups from Deep Sleep. `ESP32` / `ESP32-C3` / `ESP32-S3` require no external jumper.

<details>
<summary><strong>View Battery Leaf Node Example (C++)</strong></summary>

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>

using namespace esphacluster;

EspHaCluster leaf;
RTC_DATA_ATTR int16_t sleepMinutes = 10;
uint8_t entTemp, entInterval;

void onIntervalUpdated(uint8_t idx, const char* key, int32_t val) {
    if (val >= 1 && val <= 240) sleepMinutes = static_cast<int16_t>(val);
}

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Orchard Soil Probe";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ReplaceWithStrongRandomSecretKey!";

    entTemp     = leaf.addSensor("temp", "Soil Temperature", "temperature", "°C");
    entInterval = leaf.addNumber("sleep_m", "Report Interval", 1, 240, "min", onIntervalUpdated);

    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 17.8f);
    leaf.setNumberValue(entInterval, sleepMinutes);
    leaf.setBatteryStatus(95, 3310);

    leaf.sendTelemetryAndDeepSleep(static_cast<uint32_t>(sleepMinutes) * 60UL);
}

void loop() {}
```

</details>

### D. Transparent Chunked MQTT & Remote NTP Tunnel (with Cumulative Retry & Auto-Rediscovery)

Migrate complex multi-entity MQTT applications (thermostats, coop/gate controllers, smart sockets) without rewriting JSON schemas:

- **Cumulative Multi-Chunk Reassembly + End-to-End AEAD ACK**: Payloads up to `1,086 bytes` (up to 8 encrypted `144-byte` chunks) are segmented, paced with live RX draining, and reassembled by the Leader. Retransmissions (up to 3 attempts) preserve the same `transferId` so any single missing chunk completes the existing reassembly slot on the Leader and exits immediately upon receiving the encrypted `PKT_ACK_MAILBOX` confirmation.
- **Automatic Broker & Home Assistant Recovery**: Both Home Assistant birth messages (`homeassistant/status = online`) **and** Mosquitto broker restarts (`mqttConnected: 0 → 1` / `__REDISC__` broadcast) automatically trigger all Leader and Follower nodes to re-register subscriptions and re-publish Auto-Discovery + live state within ~1 second.
- **Topic Length Best Practice (`≤ 55 bytes`)**: `PayloadTunnelMqttPub::topic` carries 55 characters + `NUL` inside chunk 0 to fit within the 250-byte ESP-NOW v1 MTU. Keep Home Assistant discovery topics compact (e.g. `homeassistant/switch/pg/faro/config`) while preserving full `uniq_id` values inside the JSON payload.
- **Mediated One-Shot NTP**: Follower gateways can query **one-shot NTP UTC time over ESP-NOW** (`requestClusterNtpEpoch()`) while completely disconnected from the Wi-Fi router. See [`examples/04_Advanced_CustomMqttTunnel`](examples/04_Advanced_CustomMqttTunnel/04_Advanced_CustomMqttTunnel.ino).

---

## Home Assistant Control Plane

Upon MQTT connection, the active Leader automatically provisions a supervisor device named **`Cluster Gateway ESP-NOW`** *(default entity names are currently in Italian and can be renamed directly in Home Assistant or in source)*:

| Entity (Default Name) | Type | Function |
| :--- | :---: | :--- |
| **Gateway Leader Attivo** | `sensor` | Displays current Leader name, 32-bit Hex NodeID, and 802.11 channel. |
| **Score Stabilita Leader** | `sensor` | Real-time RF & broker health score ($0 \dots 1000$). |
| **Nodi Accoppiati Attivi** | `sensor` | Total authorized nodes stored in the replicated NVS Whitelist. |
| **Contatore Failover** | `sensor` | Cumulative leadership transitions. |
| **Abilita Pairing Nuovi Nodi (60s)** | `button` | Opens a 60-second cryptographic onboarding window to issue unique 256-bit `NODE_KEY`s. |
| **Revoca Nodo (ID Hex 8 cifre)** | `text` | Broadcasts an authenticated cluster-wide revocation banning a compromised/lost NodeID across all gateways. |
| **Forza Rielezione Leader** | `button` | Forces immediate Leader step-down for live failover verification. |

---

## System Architecture & Protocol Deep Dive

```mermaid
flowchart LR
    subgraph LAN["IP Network"]
        HA["Home Assistant\nMQTT Broker"] <--> AP["802.11 Access Point\n(Single Associated Client)"]
    end

    subgraph Cluster["EspHaCluster Layer-2 Domain (RFC 8439 ChaCha20-Poly1305)"]
        AP <== "802.11 STA + MQTT\n[ELECTED LEADER]" ==> GW1["Gateway A (Garage)\nRSSI: -56 dBm | Score: 522"]
        AP -. "Unassociated Standby\n[FOLLOWER / RELAY]" .- GW2["Gateway B (Coop Controller)\nRSSI: -73 dBm | Score: 386"]

        GW1 <== "ESP-NOW Trunk" ==> GW2
        GW2 <== "Multi-Hop Trunk" ==> GW3["Gateway C (Remote Barn - 250m)\nAir-Gapped (No Wi-Fi) | Score: 0"]

        L1["Leaf Node 01 (ESP8266)\nDeep Sleep | 22 ms TX+ACK"] -- "ESP-NOW" --> GW3
        L2["Leaf Node 02 (ESP32-C3)\nDeep Sleep | 20 ms TX+ACK"] -- "ESP-NOW" --> GW2
    end
```

### 1. Zero-Association RF Scoring & Leader Election

Standby gateways measure their RF link quality toward the target router SSID using a targeted single-channel active probe (`~110 ms` every 30 minutes) **without executing `802.11` authentication or DHCP**. Each gateway computes a bounded stability score $S \in [0, 1000]$:

$$S = \text{clamp}\Big( (\text{RSSI}_{\text{EMA}} + 100) \times 8 - (\sigma_{\text{RSSI}} \times 12) + B_{\text{MQTT}} + B_{\text{Hyst}} + B_{\text{Arch}},\ 5,\ 1000 \Big)$$

| Term | Weight | Purpose |
| :--- | :---: | :--- |
| $\text{RSSI}_{\text{EMA}}$ | $0 \dots 480$ | Exponential moving average of router RSSI over $[-100, -40]\ \text{dBm}$. |
| $\sigma_{\text{RSSI}}$ | $-12 \times \Delta\text{dBm}$ | Penalizes multipath fading and unstable links with high variance. |
| $B_{\text{MQTT}}$ | $+100\ / -250$ | Rewards active broker reachability; heavily penalizes a Leader unable to reach MQTT for $>12\ \text{s}$. |
| $B_{\text{Hyst}}$ | $+50$ | Sticky-leader hysteresis (`~6 dBm` equivalent) preventing leadership flapping between similar nodes. |
| $B_{\text{Arch}}$ | $+20$ | Prioritizes dual-core `ESP32` gateways over `ESP8266` when RF metrics are equal, followed by deterministic 32-bit `NodeID` tie-breaking. |

Gateways configured without Wi-Fi credentials (`wifiSsid = ""`) assign $S = 0$ permanently and never enter `CANDIDATE` or `LEADER` states.

### 2. Failover State Machine, Adaptive Zone Leader & Split-Brain Prevention

```mermaid
stateDiagram-v2
    [*] --> DISCOVERY: Boot / Targeted SSID Probe
    DISCOVERY --> FOLLOWER: Nearby Leader Heartbeat Rx (1-Hop)
    DISCOVERY --> CANDIDATE: Silence > 2.6s + Jitter (or Peer Multi-Hop & Local Wi-Fi >= -80 dBm)

    CANDIDATE --> LEADER: Highest Score in 600ms Window
    CANDIDATE --> FOLLOWER: Higher Nearby Leader / Claim Rx

    FOLLOWER --> CANDIDATE: Leader Timeout (10s)\nor Local Score > Leader + 65
    FOLLOWER --> LEADER: Peer Link Quality < 50% & Local Wi-Fi >= -80 dBm\n(Promote to Autonomous Zone Leader - 10m Hold)
    LEADER --> FOLLOWER: Higher-Score Nearby Leader (6 Clean 1Hz HBs)\n(Immediate STA Disconnect)
```

- **Continuous Peer Link Quality (`getPeerLinkQualityPct()`, `0..100%`)**: Computed in real time from 1 Hz heartbeat inter-arrival continuity, Multi-Hop distance, and end-to-end tunnel ACK delivery.
- **Symbolic `NODE_ID_LEADER` Multi-Hop Routing & Sticky Zone Lock**: Followers lock onto their nearest healthy Leader (ignoring distant stray heartbeats while instantly adopting a newly elected Leader after a step-down) and address `PKT_TUNNEL_SUB_REG` / `PKT_TUNNEL_MQTT_PUB` to `NODE_ID_LEADER`, allowing intermediate Follower repeaters to transparently relay traffic across up to 3 hops.
- **Cross-Platform Baseband RX Keep-Alive**:
  - **ESP8266 (NonOS SDK)**: Unassociated Follower gateways automatically anchor a hidden, 0-client `WIFI_AP_STA` interface to the cluster channel (`WIFI_NONE_SLEEP`) so hardware MAC filtering never drops broadcast ESP-NOW frames, switching cleanly to pure `WIFI_STA` when elected Leader.
  - **ESP32 / ESP32-C3 / ESP32-S3**: Enforces `WIFI_PS_NONE` across unassociated Follower and active Leader states so asynchronous ESP-NOW frames are never missed between DTIM intervals, with handshake-safe SSID probing that never interrupts `WiFi.begin()`.

### 3. Wire Format & End-to-End RFC 8439 Security

Every packet fits strictly within the **250-byte ESP-NOW v1 MTU** for bit-exact interoperability across `ESP8266` and `ESP32`:

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
| Magic (0xE8)  |  Network ID   |  Packet Type  | Flags/TTL/Key |  Bytes 0..3
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     Source Node ID (32-bit)                   |  Bytes 4..7
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Destination Node ID (32-bit)                |  Bytes 8..11
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                  Monotonic Sequence Nonce (32-bit)            |  Bytes 12..15
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|      Boot Counter (16-bit)    |   Hop Count   |  Payload Len  |  Bytes 16..19
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
~               ChaCha20 Ciphertext (0 .. 214 Bytes)            ~  Bytes 20..20+N
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
|            Poly1305 Authentication Tag (128-bit / 16 B)       |  Last 16 Bytes
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- **Startup Self-Verification & Self-Healing Keys**: `ClusterCrypto::selfTestRfc8439()` validates the internal `ChaCha20-Poly1305` engine against the normative **IETF RFC 8439 §2.8.2** test vector before enabling the radio interface. Auto-trusted gateways automatically re-derive and self-heal their NVS/LittleFS `NODE_KEY` whenever `networkId` or `installPassphrase` is updated.
- **RFC 6479 32-Packet Sliding-Window Anti-Replay**: Each peer record maintains a monotonic `(bootCount, lastSeqNonce, replayBitmap)` 32-packet sliding window (incrementing `bootCount` on all non-Deep-Sleep resets via `esp_reset_reason()` / `rst_info`). Out-of-order chunks arriving via parallel direct and Multi-Hop paths are accepted seamlessly while duplicate or replayed frames are deterministically rejected.
- **Zero-Trust Multi-Hop Relaying**: The 20-byte `FrameHeader` is authenticated as Associated Data (AAD) with `TTL` and `hopCount` masked to zero. Intermediate range-extender gateways decrement `TTL` and forward encrypted frames **without decrypting the payload or holding the leaf sensor's private 256-bit `NODE_KEY`**.

### 4. RTC-Cached Deep Sleep & Piggybacked ACK Mailbox

```mermaid
sequenceDiagram
    participant Leaf as Battery Leaf (ESP32 / ESP8266)
    participant Relay as Nearest Gateway / Leader
    participant HA as Home Assistant (MQTT)

    HA->>Relay: User updates "Wakeup Interval = 30 min" (Node asleep)
    Note over Relay: Queued in Sleeping-Node Mailbox
    Note over Leaf: Deep Sleep (12 µA)
    Leaf->>Leaf: Timer Wakeup + Restore Channel/Nonce from RTC RAM (0.1 ms)
    Leaf->>Relay: PKT_ENTITY_TELEMETRY [ackReq=1, ChaCha20-Poly1305] (2 ms)
    Relay-->>Leaf: PKT_ACK_MAILBOX [cmd: entity=2, val=30, epochUtc] (2 ms)
    Leaf->>Leaf: Execute Callback + Save State to RTC RAM -> Deep Sleep
    Note over Leaf: Total Awake Window: ~22 ms
    Relay->>HA: Publish Telemetry JSON + Updated State
```

#### Measured Energy Budget (`1500 mAh LiFePO4` Direct `3.2V`, 10-Minute Interval)

| Phase | Duration | Average Current | Charge per Cycle |
| :--- | :---: | :---: | :---: |
| Wakeup, Sensor Read & AEAD Encrypt | `14 ms` | `42 mA` | `0.59 mAs` |
| 802.11 ESP-NOW TX + RX ACK Window | `8 ms` | `115 mA` | `0.92 mAs` |
| Deep Sleep (`599.978 s`) | `~600 s` | `15 µA` | `9.00 mAs` |
| **Total per 10-Minute Cycle** | **`600 s`** | **`17.5 µA` avg** | **`10.51 mAs` (~3.2+ Years theoretical)** |

> **Measurement Note**: Figures refer to a bare ESP module powered directly from a `3.2V` LiFePO4 cell (without onboard LDO voltage regulator or USB-to-UART bridge). Standard dev boards with AMS1117/CP2102 draw higher quiescent current during Deep Sleep.

---

## API Specification

<details>
<summary><strong>View Full API Reference Table</strong></summary>

| Method | Scope | Description |
| :--- | :---: | :--- |
| `bool begin(const ClusterConfig& cfg)` | All | Runs RFC 8439 self-test, initializes NVS/RTC storage, derives keys, and starts ESP-NOW HAL. |
| `void loop()` | Gateway | Non-blocking RX processor, Multi-Hop router, Election FSM, and Leader MQTT client loop. |
| `bool isLeader() const` | Gateway | Returns `true` if this node currently holds the single Wi-Fi STA / MQTT lease. |
| `bool isHaReachable() const` | Gateway | Returns `true` if MQTT is active locally (Leader) or via an active upstream Leader (Follower). |
| `uint8_t getPeerLinkQualityPct() const` | Gateway | Returns real-time ESP-NOW link quality (`0..100%`) toward the tracked Peer Leader. |
| `uint8_t addSensor / addBinarySensor(...)` | All | Registers auto-discovered telemetry entities. |
| `uint8_t addSwitch / addNumber / addButton(...)` | All | Registers bidirectional entities with command callbacks and automatic Deep-Sleep Mailbox queuing. |
| `void setBatteryStatus(uint8_t pct, uint16_t mv)` | Leaf | Exposes diagnostic battery percentage and voltage attributes to Home Assistant. |
| `void sendTelemetryAndDeepSleep(uint32_t sec)` | Leaf | Executes onboarding (if unpaired), encrypted TX, 2 ms ACK Mailbox retrieval, channel recovery, and Deep Sleep. |
| `void registerCustomMqttTunnel(...)` | Gateway | Binds custom MQTT command wildcards and HA birth rediscovery hooks across the ESP-NOW mesh. |
| `bool publishCustomMqtt(topic, payload, retain)` | Gateway | Publishes directly if Leader, or tunnels segmented AEAD frames through ESP-NOW if Follower. |
| `bool requestClusterNtpEpoch(uint32_t& epoch)` | Gateway | Queries one-shot SNTP directly if Leader, or requests mediated NTP time over ESP-NOW from the Leader if Follower. |

</details>

---

## Supported Hardware

| SoC Family | Tested Targets | Persistent Storage | Deep-Sleep Cache |
| :--- | :--- | :--- | :--- |
| **ESP32** *(Xtensa LX6)* | ESP32-WROOM-32D / DevKit V1 / NodeMCU-32S | NVS (`Preferences`) | `RTC_DATA_ATTR` (8 KB RTC SRAM) |
| **ESP32-C3** *(RISC-V)* | ESP32-C3-DevKitM-1 / Seeed XIAO ESP32C3 | NVS (`Preferences`) | `RTC_DATA_ATTR` |
| **ESP32-S3** *(Xtensa LX7)* | ESP32-S3-DevKitC-1 | NVS (`Preferences`) | `RTC_DATA_ATTR` |
| **ESP8266** *(Tensilica L106)* | Wemos D1 Mini / D1 R2 / NodeMCU v2/v3 | `LittleFS` | `ESP.rtcUserMemory` |

---

## Licensing

**100% free for personal, homelab, academic, and open-source projects under GNU GPLv3.**

**`EspHaCluster`** is Copyright © 2026 **[lellosant](https://github.com/lellosant)** and is available under a **Dual-License** model:

1. **Open-Source License (`GNU GPLv3`)**: Free to use, modify, and distribute for personal, academic, maker, and open-source projects under the terms of the [GNU General Public License v3.0](LICENSE) (`GPL-3.0-only`). Any firmware or hardware product integrating `EspHaCluster` under this license must disclose its complete corresponding source code and allow end-user firmware modification in accordance with GPLv3 Section 6.
2. **Commercial / OEM License**: Companies, hardware manufacturers, and system integrators wishing to embed `EspHaCluster` in **closed-source, proprietary commercial products** without GPLv3 source-code disclosure obligations must acquire a separate Commercial License from the author. For commercial licensing inquiries, please contact **[@lellosant](https://github.com/lellosant)**.

Contributions are governed by the [Contributor License Agreement](CONTRIBUTING.md).