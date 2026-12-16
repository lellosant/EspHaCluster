# Changelog

## [1.0.0] - 2026-12-16
### Added
- Cross-platform HAL for **ESP32** (`ESP32`, `ESP32-C3`, `ESP32-S3`) and **ESP8266** (`Wemos D1 Mini`, `NodeMCU`).
- Automatic **Single-Leader Wi-Fi Election** based on passive Router SSID RSSI EMA, jitter penalty, and sticky hysteresis bonus (`+55 pts`), keeping **only 1 client connected to the home Wi-Fi router**.
- Automatic **~4-second Failover** to the 2nd most stable Gateway on power loss or Router/MQTT outage.
- Support for **Wi-Fi-less Range Extender Gateways** (`wifiSsid = ""`) operating purely over Multi-Hop ESP-NOW.
- Self-contained **RFC 8439 `ChaCha20-Poly1305` (256-bit key, 128-bit tag)** + `SHA-256` with startup RFC 8439 self-test.
- **Home Assistant MQTT Auto-Discovery** for Supervisor Device, Compact Entities, and Transparent Chunked MQTT Tunneling + Remote NTP-over-ESPNOW.
- **60-second Home Assistant Pairing** with per-node 256-bit random keys, cluster-wide Whitelist sync, and 1-click **Node Revocation**.
- **Ultra-Low-Power Battery Leaf mode** (`~22 ms` awake time, RTC RAM channel/nonce persistence, and **Sleeping-Node Command Mailbox** delivered inside the 2 ms ESP-NOW ACK).
