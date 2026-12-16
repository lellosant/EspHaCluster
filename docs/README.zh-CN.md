<div align="center">

# EspHaCluster

**面向 Home Assistant 的高可用 ESP-NOW 加密集群与单主网关 Wi-Fi/MQTT 桥接协议**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](../README.md#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · [Italiano](README.it.md) · [Español](README.es.md) · [Deutsch](README.de.md) · [Français](README.fr.md) · **简体中文** · [Português](README.pt.md)

</div>

---

## 技术概述

**`EspHaCluster`** 是一套无需任何额外射频模块、专为 **ESP32**（`ESP32`、`ESP32-C3`、`ESP32-S3`）与 **ESP8266** 打造的确定性二层加密集群协议，原生支持 **Home Assistant (MQTT 自动发现)**：

- **路由器仅保持唯一连接**：无论部署多少台常电网关，集群通过无关联 SSID 信号质量评估（EMA RSSI 与抖动惩罚）自动选举出**唯一一台主网关（Leader）**连接家用 Wi-Fi 路由器与 MQTT 服务器；其余网关全部断开路由器连接（对家用路由器产生 `0` 负载）。
- **约 4 秒自动故障切换（Failover）**：当主网关断电或失去 MQTT 连接时，**信号第二稳定的备用网关**将在约 4 秒内自动接管主网关角色并无缝恢复全网通信。
- **无 Wi-Fi 纯中继扩展网关（`wifiSsid = ""`）**：在距离路由器数百米、完全没有 Wi-Fi 覆盖的农场、仓库或温室部署网关时，只需将 `wifiSsid` 留空，设备即可自动扫描并锁定集群 ESP-NOW 信道，提供最多 3 跳（Multi-Hop）加密转发并在 Home Assistant 中暴露自身继电器与传感器。
- **2.5～3 年以上电池续航（单次唤醒仅 `~22 ms`）**：深度睡眠节点将信道与防重放计数器保存在零磨损 RTC 内存中；每次唤醒仅发送 1 个加密帧，并通过 `2 ms` 的 `PKT_ACK_MAILBOX` 确认包即时接收睡眠期间 Home Assistant 下发的控制指令。
- **IETF RFC 8439 军用级加密**：内置零外部依赖的 **`ChaCha20-Poly1305`（256 位密钥 + 完整 128 位认证标签）**，同时保护单播与广播帧，彻底突破 ESP8266 硬件加密最多 6 个节点的限制。

---

## 安装方式

### PlatformIO (`platformio.ini`)

```ini
[env:esp32]
platform = espressif32          ; 或 espressif8266（例如 board = d1_mini）
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    https://github.com/lellosant/EspHaCluster.git
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE 或本地移植
下载本仓库 `.ZIP` 压缩包并通过 **项目 → 加载库 → 添加 .ZIP 库...** 导入（需同时安装 `PubSubClient`），或直接将 `EspHaCluster` 文件夹复制到项目的 `lib/EspHaCluster` 目录。

---

## 快速上手

### 1. 自动故障切换主/备网关 (`CLUSTER_ROLE_GATEWAY`)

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
    cfg.nodeName          = "Garage Gateway";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "YourStrongSecretClusterKey256!";
    cfg.wifiSsid          = "YOUR_WIFI_SSID";
    cfg.wifiPassword      = "YOUR_WIFI_PASSWORD";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "车库温度", "temperature", "°C");
    entRelay = cluster.addSwitch("light", "车库照明", onRelayCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 22.0f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

*(若需配置为**无 Wi-Fi 远程多跳中继网关**，只需将 `cfg.wifiSsid = ""` 和 `cfg.mqttHost = ""` 留空即可)。*

### 2. 超低功耗深度睡眠电池传感器 (`CLUSTER_ROLE_BATTERY_LEAF`)
> **ESP8266 硬件提示**：在 ESP8266（如 Wemos D1 Mini）上需将 `D0` (`GPIO16`) 连接至 `RST` 引脚以支持定时唤醒；`ESP32` 系列无需外部跳线。推荐使用 `3.2V LiFePO4` 磷酸铁锂电池直接为 `3V3` 引脚供电。

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
uint8_t entTemp;

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Greenhouse Sensor";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "YourStrongSecretClusterKey256!";

    entTemp = leaf.addSensor("temp", "土壤温度", "temperature", "°C");
    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 18.6f);
    leaf.setBatteryStatus(96, 3310);
    leaf.sendTelemetryAndDeepSleep(600); // 唤醒仅 ~22 ms -> 休眠 10 分钟
}

void loop() {}
```

---

## Home Assistant 60 秒安全配对与节点吊销

主网关会自动在 Home Assistant 中创建 **`Cluster Gateway ESP-NOW`** 管理设备：
- **60 秒安全配对窗口**：点击配对按钮后为新上电的传感器生成独立的硬件真随机 256 位密钥（`NODE_KEY`），并自动同步至集群内所有备用网关的白名单中。
- **一键吊销节点**：若室外传感器丢失或被盗，只需在 Home Assistant 文本框中输入其 8 位十六进制 ID，所有网关将立即永久拉黑该节点，无需重新刷写任何设备固件。

---

## 许可协议（双许可：GNU GPLv3 / 商业授权）

**`EspHaCluster`** 版权所有 © 2026 **[lellosant](https://github.com/lellosant)**，采用**双重许可（Dual-License）**模式发布：
1. **开源许可 (`GNU GPLv3`)**：个人、学术研究、创客及开源项目可依据 [GNU General Public License v3.0](../LICENSE) 免费使用、修改与分发（基于本协议分发的产品须完整开源其固件代码并允许终端用户刷写）。
2. **商业 / OEM 授权**：希望将 `EspHaCluster` 集成至**闭源专有商业产品**中的企业、硬件制造商或系统集成商，请联系作者 **[@lellosant](https://github.com/lellosant)** 获取独立的商业授权（Commercial License）。
