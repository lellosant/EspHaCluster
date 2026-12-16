<div align="center">

# EspHaCluster

**Cluster Mesh ESP-NOW de Alta Disponibilidade e Bridge Wi-Fi/MQTT de Líder Único para Home Assistant**

[![CI Build](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml/badge.svg)](https://github.com/lellosant/EspHaCluster/actions/workflows/ci.yml)
[![Release](https://img.shields.io/badge/version-1.0.0-0066cc.svg)](../CHANGELOG.md)
[![Architectures](https://img.shields.io/badge/arch-ESP32%20%7C%20ESP32--C3%20%7C%20ESP32--S3%20%7C%20ESP8266-1f2937.svg)](../README.md#supported-hardware)
[![Cryptography](https://img.shields.io/badge/crypto-RFC%208439%20ChaCha20--Poly1305-059669.svg)](../SECURITY.md)
[![License](https://img.shields.io/badge/license-GPLv3%20%7C%20Commercial-b45309.svg)](../LICENSE)

[English](../README.md) · [Italiano](README.it.md) · [Español](README.es.md) · [Deutsch](README.de.md) · [Français](README.fr.md) · [简体中文](README.zh-CN.md) · **Português**

</div>

---

## Visão Geral Técnica

**`EspHaCluster`** é um protocolo de cluster Camada 2 determinístico e criptografado de ponta a ponta para microcontroladores **ESP32** (`ESP32`, `ESP32-C3`, `ESP32-S3`) e **ESP8266**, projetado para integração nativa com o **Home Assistant (MQTT Auto-Discovery)** sem necessidade de rádios externos:

- **Apenas Um Cliente no Roteador Wi-Fi**: Entre múltiplos gateways alimentados na tomada, **somente o Líder eleito** (aquele com melhor RSSI médio e menor jitter em relação ao roteador) mantém conexão Wi-Fi STA e MQTT ativa.
- **Failover Automático em ~4 Segundos**: Todos os demais gateways permanecem desconectados do roteador (`0` carga no Wi-Fi residencial) atuando como repetidores ESP-NOW. Se o Líder perder energia ou conexão MQTT, o **segundo gateway mais estável** assume automaticamente em cerca de 4 segundos.
- **Repetidores Multi-Hop Sem Wi-Fi (`wifiSsid = ""`)**: Instale gateways a centenas de metros fora do alcance do Wi-Fi; eles descobrem automaticamente o canal ESP-NOW do cluster, retransmitem pacotes em até 3 saltos e expõem seus próprios relés e sensores no Home Assistant.
- **2,5 a 3+ Anos de Bateria (`~22 ms` acordado)**: Sensores em Deep Sleep armazenam o canal e o contador anti-replay na memória RTC, enviam um único pacote criptografado e recebem comandos pendentes do Home Assistant dentro do pacote `ACK` de `2 ms` (*Mailbox para Nós Adormecidos*).
- **Criptografia IETF RFC 8439**: Autenticação **`ChaCha20-Poly1305` de 256 bits com tag completa de 128 bits** em pacotes Unicast e Broadcast, superando o limite de hardware de 6 pares do ESP8266.

---

## Instalação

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
Baixe o repositório como arquivo `.ZIP` (**Sketch → Incluir Biblioteca → Adicionar biblioteca .ZIP...**, instalando também `PubSubClient`), ou copie a pasta `EspHaCluster` para `lib/EspHaCluster`.

---

## Início Rápido

### 1. Gateway Redundante com Auto-Failover (`CLUSTER_ROLE_GATEWAY`)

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
    cfg.nodeName          = "Gateway Garagem";
    cfg.role              = CLUSTER_ROLE_GATEWAY;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ChaveSecretaForteDoCluster256!";
    cfg.wifiSsid          = "SEU_WIFI_SSID";
    cfg.wifiPassword      = "SUA_SENHA_WIFI";
    cfg.mqttHost          = "192.168.1.100";
    cfg.mqttUser          = "mqtt_user";
    cfg.mqttPassword      = "mqtt_password";

    entTemp  = cluster.addSensor("temp", "Temperatura Garagem", "temperature", "°C");
    entRelay = cluster.addSwitch("luz", "Luz da Garagem", onRelayCmd);
    cluster.begin(cfg);
}

void loop() {
    cluster.loop();
    static uint32_t t = 0;
    static bool schemaSent = false;
    if (cluster.isHaReachable() && millis() - t >= 30000UL) {
        t = millis();
        cluster.setSensorFloat(entTemp, 23.1f);
        cluster.pushCompactTelemetry(!schemaSent, false);
        schemaSent = true;
    }
    delay(15);
}
```

*(Para um **Gateway Repetidor Sem Wi-Fi**, basta deixar `cfg.wifiSsid = ""` e `cfg.mqttHost = ""`).*

### 2. Sensor a Bateria em Deep Sleep (`CLUSTER_ROLE_BATTERY_LEAF`)
> **Nota de Hardware ESP8266**: Conecte `D0` (`GPIO16`) ao `RST` para despertar do Deep Sleep (nenhum fio externo é necessário no `ESP32`).

```cpp
#include <Arduino.h>
#include <EspHaCluster.h>
using namespace esphacluster;

EspHaCluster leaf;
uint8_t entTemp;

void setup() {
    ClusterConfig cfg;
    cfg.nodeName          = "Sensor Estufa";
    cfg.role              = CLUSTER_ROLE_BATTERY_LEAF;
    cfg.networkId         = 0x42;
    cfg.installPassphrase = "ChaveSecretaForteDoCluster256!";

    entTemp = leaf.addSensor("temp", "Temperatura", "temperature", "°C");
    leaf.begin(cfg);
    leaf.setSensorFloat(entTemp, 20.4f);
    leaf.setBatteryStatus(95, 3300);
    leaf.sendTelemetryAndDeepSleep(600); // Acordado ~22 ms -> dorme 10 minutos
}

void loop() {}
```

---

## Pareamento (60s) e Revogação no Home Assistant

O Líder cria automaticamente o dispositivo supervisor **`Cluster Gateway ESP-NOW`** no Home Assistant, permitindo abrir uma janela de pareamento seguro de **60 segundos** (gerando uma chave exclusiva de 256 bits por hardware para cada sensor) e **revogar instantaneamente** o ID hexadecimal de 8 dígitos de qualquer sensor perdido ou roubado em todos os gateways.

---

## Licenciamento (Licença Dupla: GNU GPLv3 / Comercial)

**`EspHaCluster`** é Copyright © 2026 **[lellosant](https://github.com/lellosant)** e disponibilizado sob **Licenciamento Duplo**:
1. **Licença Open-Source (`GNU GPLv3`)**: gratuita para projetos pessoais, acadêmicos, makers e de código aberto sob os termos da [GNU General Public License v3.0](../LICENSE).
2. **Licença Comercial / OEM**: empresas e fabricantes de hardware que desejem embarcar o `EspHaCluster` em **produtos comerciais proprietários de código fechado** devem adquirir uma Licença Comercial entrando em contato diretamente com **[@lellosant](https://github.com/lellosant)**.
