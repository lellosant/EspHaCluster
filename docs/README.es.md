<div align="center">

# EspHaCluster

**Clúster Mesh ESP-NOW de Alta Disponibilidad y Puente Wi-Fi/MQTT de Líder Único para Home Assistant**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](../README.md#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · [Italiano](README.it.md) · **Español** · [Deutsch](README.de.md) · [Français](README.fr.md) · [简体中文](README.zh-CN.md) · [Português](README.pt.md)

</div>

---

## Descripción General

**`EspHaCluster`** es un protocolo de clúster Capa-2 determinista y cifrado de extremo a extremo para microcontroladores **ESP32** (`ESP32`, `ESP32-C3`, `ESP32-S3`) y **ESP8266**, diseñado para integrarse de forma nativa con **Home Assistant (MQTT Auto-Discovery)** sin requerir hardware de radio adicional:

- **Un Único Cliente en el Router Wi-Fi**: Entre múltiples gateways conectados a la red eléctrica, **solo el Líder elegido** (aquel con mejor RSSI promedio y menor fluctuación hacia el router) mantiene activa la conexión Wi-Fi STA y MQTT.
- **Conmutación por Error (*Failover*) en ~4 Segundos**: Los demás gateways permanecen desconectados del router (`0` carga en el punto de acceso), actuando como repetidores ESP-NOW. Si el Líder pierde alimentación o conexión MQTT, el **segundo gateway más estable** asume el rol automáticamente en ~4 segundos.
- **Repetidores Multi-Salto Sin Wi-Fi (`wifiSsid = ""`)**: Permite desplegar gateways en zonas rurales o naves a cientos de metros fuera de la cobertura Wi-Fi; descubren automáticamente el canal ESP-NOW del clúster, reenvían paquetes hasta 3 saltos y exponen sus propios relés y sensores en Home Assistant.
- **Sensores a Batería de 2,5–3+ Años (`~22 ms` activos)**: Los nodos *Leaf* guardan el canal y el contador anti-repetición en memoria RTC, transmiten un único paquete cifrado y reciben comandos pendientes de Home Assistant dentro del paquete `ACK` de `2 ms` (*Buzón para Nodos Dormidos*).
- **Seguridad Criptográfica IETF RFC 8439**: Cifrado autenticado **`ChaCha20-Poly1305` de 256 bits con etiqueta íntegra de 128 bits** tanto en paquetes Unicast como Broadcast, sin el límite de 6 pares del cifrado hardware de ESP8266.

---

## Instalación

### PlatformIO (`platformio.ini`)

```ini
[env:esp32]
platform = espressif32          ; O espressif8266 (ej. board = d1_mini)
board = esp32doit-devkit-v1
framework = arduino
lib_deps =
    https://github.com/lellosant/EspHaCluster.git
    knolleary/PubSubClient @ ^2.8
```

### Arduino IDE
Descargue el repositorio en formato `.ZIP` e impórtelo desde **Programa → Incluir Librería → Añadir biblioteca .ZIP...** (instalando previamente `PubSubClient`), o copie la carpeta `EspHaCluster` dentro de `lib/EspHaCluster`.

---

## Inicio Rápido

### 1. Gateway con Conmutación Automática (`CLUSTER_ROLE_GATEWAY`)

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
    cfg.nodeName          = "Gateway Garaje";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ClaveSecretaDeInstalacion256!";
    cfg.wifiSsid          = "TU_WIFI_SSID";
    cfg.wifiPassword      = "TU_WIFI_PASSWORD";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Temperatura Garaje", "temperature", "°C");
    entRelay = cluster.addSwitch("luz", "Luz Garaje", onRelayCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 22.1f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

*(Para un **Gateway Repetidor Sin Wi-Fi**, simplemente deje `cfg.wifiSsid = ""` y `cfg.mqttHost = ""`).*

### 2. Sensor a Batería en Deep Sleep (`CLUSTER_ROLE_BATTERY_LEAF`)
> **Nota ESP8266**: Conecte `D0` (`GPIO16`) a `RST` para despertar del Deep Sleep. En `ESP32` no se requiere cable externo.

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
uint8_t entTemp;

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Sensor Invernadero";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ClaveSecretaDeInstalacion256!";

    entTemp = leaf.addSensor("temp", "Temperatura", "temperature", "°C");
    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 19.5f);
    leaf.setBatteryStatus(95, 3300);
    leaf.sendTelemetryAndDeepSleep(600); // Activo ~22 ms -> duerme 10 minutos
}

void loop() {}
```

---

## Emparejamiento (60s) y Revocación en Home Assistant

El Líder crea automáticamente el dispositivo **`Cluster Gateway ESP-NOW`** en Home Assistant:
- **Emparejamiento de 60 segundos**: pulse el botón de emparejamiento en Home Assistant al encender un nuevo sensor para asignarle una clave única aleatoria de 256 bits sincronizada en todos los gateways.
- **Revocación instantánea**: introduzca el ID hexadecimal de 8 dígitos de un nodo extraviado o robado para bloquearlo permanentemente en todo el clúster sin reprogramar ningún equipo.

---

## Licencia (Doble Licencia: GNU GPLv3 / Comercial)

**`EspHaCluster`** es Copyright © 2026 **[lellosant](https://github.com/lellosant)** bajo un modelo de **Doble Licencia**:
1. **Código Abierto (`GNU GPLv3`)**: gratuito para proyectos personales, educativos, makers y de código abierto conforme a la [GNU General Public License v3.0](../LICENSE).
2. **Licencia Comercial / OEM**: las empresas y fabricantes que deseen integrar `EspHaCluster` en **productos comerciales propietarios de código cerrado** deben adquirir una Licencia Comercial contactando directamente con **[@lellosant](https://github.com/lellosant)**.
