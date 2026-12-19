#ifndef CLUSTER_RADIO_HAL_H
#define CLUSTER_RADIO_HAL_H

#include <Arduino.h>
#include "ClusterProtocol.h"

namespace esphacluster {

struct RawRxFrame {
    uint8_t  srcMac[6];
    int8_t   rssi;
    uint8_t  len;
    uint8_t  data[ESPNOW_MAX_FRAME_LEN];
};

class ClusterRadioHal {
public:
    static bool initRadio(bool maxTxPower, bool enableModemSleep);

    // Imposta dinamicamente la potenza TX RF in dBm (es. 8.5 .. 20.5 dBm) senza ricalibrare inutilmente se invariata
    static void setTxPowerDbm(float dbm);
    static float getCurrentTxPowerDbm();

    // Restituisce il MAC STA a 6 byte e l'ID univoco a 32 bit del chip (ultimi 4 byte del MAC)
    static void getLocalMacAndId(uint8_t outMac[6], uint32_t& outNodeId);

    // Cambia il canale radio 802.11 (1..13) per ESP-NOW quando non connesso al router
    static bool setChannel(uint8_t channel);
    static uint8_t getCurrentChannel();

    // Invia un frame ESP-NOW in Broadcast (FF:FF:FF:FF:FF:FF) o Unicast senza limiti di tabella peer
    static bool sendFrame(const uint8_t* dstMacOrNullForBroadcast, const uint8_t* data, size_t len);

    // Estrae il prossimo frame ricevuto dal ring-buffer thread-safe (true se presente)
    static bool popReceivedFrame(RawRxFrame& outFrame);

    // Misura RSSI e Canale del Router SENZA connettersi/associarsi al Router!
    // (Se invece e' gia' connesso come Leader, legge WiFi.RSSI() e WiFi.channel() istantaneamente)
    static bool measureRouterSignal(const char* routerSsid, bool isConnectedAsLeader,
                                    int8_t& outRssi, uint8_t& outChannel, uint8_t restoreChannelAfterScan);

    // Connette o disconnette lo stack Wi-Fi STA dal Router (solo il Leader si connette!)
    static void connectToRouter(const char* ssid, const char* password, const char* hostname,
                                bool maxTxPower, bool enableModemSleep, bool forceLongRange11bg = false);
    static void disconnectFromRouterKeepEspNow(uint8_t keepChannel);
    static bool isRouterConnected();

    // Entra in Deep Sleep per durationSec secondi spegnendo pulitamente la radio
    static void enterDeepSleep(uint32_t durationSec);
};

} // namespace esphacluster

#endif // CLUSTER_RADIO_HAL_H
