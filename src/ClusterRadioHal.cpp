#include "ClusterRadioHal.h"
#include <string.h>

#if defined(ESP32)
  #include <WiFi.h>
  #include <esp_wifi.h>
  #include <esp_now.h>
  #include <esp_idf_version.h>
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
  extern "C" {
    #include <espnow.h>
    #include <user_interface.h>
  }
#endif

namespace esphacluster {

static const uint8_t BCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

#if defined(ESP32)
static const size_t RX_RING_SIZE = 24;
static portMUX_TYPE sRxMux = portMUX_INITIALIZER_UNLOCKED;
#define ENTER_RX_CRIT() portENTER_CRITICAL_ISR(&sRxMux)
#define EXIT_RX_CRIT()  portEXIT_CRITICAL_ISR(&sRxMux)
#define ENTER_RX_TASK() portENTER_CRITICAL(&sRxMux)
#define EXIT_RX_TASK()  portEXIT_CRITICAL(&sRxMux)
#else
static const size_t RX_RING_SIZE = 8;
#define ENTER_RX_CRIT() noInterrupts()
#define EXIT_RX_CRIT()  interrupts()
#define ENTER_RX_TASK() noInterrupts()
#define EXIT_RX_TASK()  interrupts()
#endif

static RawRxFrame sRxRing[RX_RING_SIZE];
static volatile size_t sRxHead = 0;
static volatile size_t sRxTail = 0;
static uint8_t sCurrentChannel = 1;
static bool sEspNowReady = false;
static float sCurrentTxDbm = -1.0f;

static void pushRxFromCallback(const uint8_t* mac, const uint8_t* data, int len, int8_t rssi) {
    if (!mac || !data || len < static_cast<int>(sizeof(FrameHeader)) || len > static_cast<int>(ESPNOW_MAX_FRAME_LEN)) {
        return;
    }
    if (data[0] != PROTOCOL_MAGIC_VER) {
        return; // Filtro immediato a costo zero contro traffico ESP-NOW estraneo!
    }

    ENTER_RX_CRIT();
    size_t nextHead = (sRxHead + 1) % RX_RING_SIZE;
    if (nextHead != sRxTail) {
        memcpy(sRxRing[sRxHead].srcMac, mac, 6);
        sRxRing[sRxHead].rssi = rssi;
        sRxRing[sRxHead].len  = static_cast<uint8_t>(len);
        memcpy(sRxRing[sRxHead].data, data, static_cast<size_t>(len));
        sRxHead = nextHead;
    }
    EXIT_RX_CRIT();
}

#if defined(ESP32)
  #if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
static void onEsp32Recv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    int8_t rssi = (info && info->rx_ctrl) ? static_cast<int8_t>(info->rx_ctrl->rssi) : -70;
    const uint8_t* src = info ? info->src_addr : BCAST_MAC;
    pushRxFromCallback(src, data, len, rssi);
}
  #else
static volatile int8_t sLastPromiscRssi = -65;
static void onEsp32Recv(const uint8_t* mac, const uint8_t* data, int len) {
    pushRxFromCallback(mac, data, len, sLastPromiscRssi);
}
  #endif
#elif defined(ESP8266)
static void onEsp8266Recv(uint8_t* mac, uint8_t* data, uint8_t len) {
    pushRxFromCallback(mac, data, static_cast<int>(len), -65);
}
#endif

static bool ensureBroadcastPeer() {
#if defined(ESP32)
    if (!esp_now_is_peer_exist(BCAST_MAC)) {
        esp_now_peer_info_t peer;
        memset(&peer, 0, sizeof(peer));
        memcpy(peer.peer_addr, BCAST_MAC, 6);
        peer.channel = 0; // 0 = usa sempre il canale radio corrente!
        peer.ifidx   = WIFI_IF_STA;
        peer.encrypt = false;
        if (esp_now_add_peer(&peer) != ESP_OK) {
            return false;
        }
    }
    return true;
#elif defined(ESP8266)
    if (!esp_now_is_peer_exist(const_cast<uint8_t*>(BCAST_MAC))) {
        esp_now_add_peer(const_cast<uint8_t*>(BCAST_MAC), ESP_NOW_ROLE_COMBO, sCurrentChannel, nullptr, 0);
    }
    return true;
#else
    return false;
#endif
}

#if defined(ESP8266)
static void esp8266EnableEspNowRxAp(uint8_t channel) {
    if (channel < 1 || channel > 13) channel = 1;
    // Su ESP8266 NonOS SDK, in puro WIFI_STA non associato a un AP, il filtro RX baseband
    // non mantiene aperto l'ascolto dei frame broadcast ESP-NOW (FF:FF:FF:FF:FF:FF).
    // Un SoftAP nascosto con 0 client massimi sul canale desiderato tiene l'RX sempre attivo!
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP("ehc_rx", "12345678", channel, true, 0);
    wifi_set_channel(channel);
    WiFi.setSleepMode(WIFI_NONE_SLEEP);
}
#endif

bool ClusterRadioHal::initRadio(bool maxTxPower, bool enableModemSleep) {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
#if defined(ESP8266)
    // Evita che l'SDK si riconnetta da solo a un vecchio SSID salvato (bloccherebbe il canale ESP-NOW)
    WiFi.disconnect(false);
    esp8266EnableEspNowRxAp(sCurrentChannel);
#else
    WiFi.mode(WIFI_STA);
#endif

#if defined(ESP32)
    (void)enableModemSleep;
    // FIX CRITICO ESP32: un Gateway/Follower ESP-NOW NON associato a un AP non ha beacon DTIM:
    // se WIFI_PS_MIN_MODEM e' attivo, la radio spegne l'RX e perde comandi, probe e heartbeat ESP-NOW!
    esp_wifi_set_ps(WIFI_PS_NONE);
    // Scansiona sempre tutti i canali e sceglie l'AP col segnale piu' forte (fondamentale con reti Mesh/Extender!)
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    sCurrentTxDbm = -1.0f;
    setTxPowerDbm(maxTxPower ? 20.0f : 13.0f);

    if (sEspNowReady) {
        esp_now_deinit();
        sEspNowReady = false;
    }
    if (esp_now_init() != ESP_OK) {
        return false;
    }
    esp_now_register_recv_cb(onEsp32Recv);
    sEspNowReady = true;
    return ensureBroadcastPeer();

#elif defined(ESP8266)
    WiFi.setSleepMode(enableModemSleep ? WIFI_MODEM_SLEEP : WIFI_NONE_SLEEP);
    sCurrentTxDbm = -1.0f;
    setTxPowerDbm(maxTxPower ? 17.0f : 13.5f);

    if (sEspNowReady) {
        esp_now_deinit();
        sEspNowReady = false;
    }
    if (esp_now_init() != 0) {
        return false;
    }
    esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
    esp_now_register_recv_cb(onEsp8266Recv);
    sEspNowReady = true;
    return ensureBroadcastPeer();
#endif
}

void ClusterRadioHal::setTxPowerDbm(float dbm) {
#if defined(ESP32)
    // Su ESP32 v1 originale (CONFIG_IDF_TARGET_ESP32), phy_init_data.h (riga 78) limita il tetto fisico a 78 (19.5 dBm)
    // e esp_wifi_get_max_tx_power() restituisce 72 (18 dBm intero di wifi_country_t) per tutto il range [72..79].
    // Su ESP32-C3/S3 invece phy_init_data arriva a 80 (20.0 dBm).
  #if defined(CONFIG_IDF_TARGET_ESP32)
    const int8_t TOP_QDBM = 78;
    const int8_t TOP_READBACK_QDBM = 72;
    const float  TOP_EFF_DBM = 19.5f;
  #else
    const int8_t TOP_QDBM = 80;
    const int8_t TOP_READBACK_QDBM = 80;
    const float  TOP_EFF_DBM = 20.0f;
  #endif

    int8_t qDbm = 34; // 8.5 dBm
    int8_t expectedReadback = 34;
    float eff = 8.5f;
    if (dbm >= 19.2f)      { qDbm = TOP_QDBM; expectedReadback = TOP_READBACK_QDBM; eff = TOP_EFF_DBM; }
    else if (dbm >= 17.5f) { qDbm = 72;       expectedReadback = 72;                eff = 18.0f; }
    else if (dbm >= 16.0f) { qDbm = 66;       expectedReadback = 66;                eff = 16.5f; }
    else if (dbm >= 14.5f) { qDbm = 60;       expectedReadback = 60;                eff = 15.0f; }
    else if (dbm >= 12.5f) { qDbm = 52;       expectedReadback = 52;                eff = 13.0f; }
    else if (dbm >= 10.5f) { qDbm = 44;       expectedReadback = 44;                eff = 11.0f; }

    int8_t hwQuarter = 0;
    bool hwOk = (esp_wifi_get_max_tx_power(&hwQuarter) == ESP_OK);
    bool hwMismatch = (hwOk && hwQuarter != expectedReadback);

    if (sCurrentTxDbm < 0.0f || hwMismatch || (eff - sCurrentTxDbm) >= 0.2f || (sCurrentTxDbm - eff) >= 0.2f) {
        if (esp_wifi_set_max_tx_power(qDbm) == ESP_OK) {
            sCurrentTxDbm = eff;
        } else {
            sCurrentTxDbm = -1.0f; // Riprova al ciclo successivo appena il driver Wi-Fi e' avviato
        }
    }
#elif defined(ESP8266)
    if (dbm < 8.5f) dbm = 8.5f;
    if (dbm > 20.5f) dbm = 20.5f;
    float eff = static_cast<int>(dbm * 2.0f + 0.5f) * 0.5f;
    if (sCurrentTxDbm < 0.0f || (eff - sCurrentTxDbm) >= 0.45f || (sCurrentTxDbm - eff) >= 0.45f) {
        sCurrentTxDbm = eff;
        WiFi.setOutputPower(eff);
    }
#else
    sCurrentTxDbm = dbm;
#endif
}

float ClusterRadioHal::getCurrentTxPowerDbm() {
#if defined(ESP32)
    if (sCurrentTxDbm > 0.0f) {
        return sCurrentTxDbm;
    }
    int8_t hwQuarter = 0;
    if (esp_wifi_get_max_tx_power(&hwQuarter) == ESP_OK && hwQuarter > 0) {
        return static_cast<float>(hwQuarter) * 0.25f;
    }
    return 19.5f;
#else
    return (sCurrentTxDbm > 0.0f) ? sCurrentTxDbm : 17.0f;
#endif
}

void ClusterRadioHal::getLocalMacAndId(uint8_t outMac[6], uint32_t& outNodeId) {
    WiFi.macAddress(outMac);
    outNodeId = (static_cast<uint32_t>(outMac[2]) << 24) |
                (static_cast<uint32_t>(outMac[3]) << 16) |
                (static_cast<uint32_t>(outMac[4]) << 8)  |
                (static_cast<uint32_t>(outMac[5]));
    if (outNodeId == 0 || outNodeId == NODE_ID_BROADCAST) {
        outNodeId = 0x00000001UL;
    }
}

bool ClusterRadioHal::setChannel(uint8_t channel) {
    if (channel < 1 || channel > 13) return false;
    sCurrentChannel = channel;
#if defined(ESP32)
    esp_wifi_set_promiscuous(true);
    esp_err_t err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
    return (err == ESP_OK);
#elif defined(ESP8266)
    if ((WiFi.getMode() & WIFI_AP) != 0) {
        struct softap_config apCfg;
        if (wifi_softap_get_config(&apCfg) && apCfg.channel != channel) {
            apCfg.channel = channel;
            wifi_softap_set_config_current(&apCfg);
        }
    }
    bool ok = wifi_set_channel(channel);
    // FIX: su ESP8266 il peer broadcast e' creato con il canale del momento (es. 1) e le trasmissioni
    // usano il canale del peer: va riallineato ad ogni cambio canale, altrimenti i probe di Discovery
    // partono sempre sul canale iniziale!
    if (sEspNowReady && esp_now_is_peer_exist(const_cast<uint8_t*>(BCAST_MAC))) {
        esp_now_set_peer_channel(const_cast<uint8_t*>(BCAST_MAC), channel);
    }
    return ok;
#endif
}

uint8_t ClusterRadioHal::getCurrentChannel() {
    if (WiFi.status() == WL_CONNECTED) {
        sCurrentChannel = static_cast<uint8_t>(WiFi.channel());
    }
    return sCurrentChannel;
}

bool ClusterRadioHal::sendFrame(const uint8_t* dstMacOrNullForBroadcast, const uint8_t* data, size_t len) {
    if (!sEspNowReady || !data || len == 0 || len > ESPNOW_MAX_FRAME_LEN) return false;
    const uint8_t* target = dstMacOrNullForBroadcast ? dstMacOrNullForBroadcast : BCAST_MAC;
    bool isBcast = (memcmp(target, BCAST_MAC, 6) == 0);

#if defined(ESP32)
    if (isBcast) {
        ensureBroadcastPeer();
        return (esp_now_send(BCAST_MAC, data, len) == ESP_OK);
    } else {
        // Per evitare di saturare la tabella peer con centinaia di nodi,
        // aggiungiamo temporaneamente il peer unicast se non esiste o usiamo broadcast indirizzato nell'header!
        bool tempAdded = false;
        if (!esp_now_is_peer_exist(target)) {
            esp_now_peer_info_t peer;
            memset(&peer, 0, sizeof(peer));
            memcpy(peer.peer_addr, target, 6);
            peer.channel = 0;
            peer.ifidx   = WIFI_IF_STA;
            peer.encrypt = false;
            if (esp_now_add_peer(&peer) == ESP_OK) {
                tempAdded = true;
            } else {
                // Tabella piena -> fallback trasparente a livello MAC broadcast (filtrato da dstNodeId nell'header!)
                return (esp_now_send(BCAST_MAC, data, len) == ESP_OK);
            }
        }
        esp_err_t res = esp_now_send(target, data, len);
        if (tempAdded) {
            esp_now_del_peer(target);
        }
        return (res == ESP_OK);
    }
#elif defined(ESP8266)
    if (isBcast) {
        ensureBroadcastPeer();
        return (esp_now_send(const_cast<uint8_t*>(BCAST_MAC), const_cast<uint8_t*>(data), static_cast<int>(len)) == 0);
    } else {
        bool tempAdded = false;
        if (!esp_now_is_peer_exist(const_cast<uint8_t*>(target))) {
            if (esp_now_add_peer(const_cast<uint8_t*>(target), ESP_NOW_ROLE_COMBO, sCurrentChannel, nullptr, 0) == 0) {
                tempAdded = true;
            } else {
                return (esp_now_send(const_cast<uint8_t*>(BCAST_MAC), const_cast<uint8_t*>(data), static_cast<int>(len)) == 0);
            }
        }
        int res = esp_now_send(const_cast<uint8_t*>(target), const_cast<uint8_t*>(data), static_cast<int>(len));
        if (tempAdded) {
            esp_now_del_peer(const_cast<uint8_t*>(target));
        }
        return (res == 0);
    }
#endif
}

bool ClusterRadioHal::popReceivedFrame(RawRxFrame& outFrame) {
    bool found = false;
    ENTER_RX_TASK();
    if (sRxTail != sRxHead) {
        outFrame = sRxRing[sRxTail];
        sRxTail = (sRxTail + 1) % RX_RING_SIZE;
        found = true;
    }
    EXIT_RX_TASK();
    return found;
}

bool ClusterRadioHal::measureRouterSignal(const char* routerSsid, bool isConnectedAsLeader,
                                          int8_t& outRssi, uint8_t& outChannel, uint8_t restoreChannelAfterScan) {
    if (!routerSsid || routerSsid[0] == '\0') return false;

    if (isConnectedAsLeader) {
        if (WiFi.status() == WL_CONNECTED) {
            outRssi    = static_cast<int8_t>(WiFi.RSSI());
            outChannel = static_cast<uint8_t>(WiFi.channel());
            sCurrentChannel = outChannel;
            return true;
        }
        // FIX: mentre il Leader sta eseguendo l'handshake Wi-Fi/DHCP, NON lanciare WiFi.scanNetworks():
        // su ESP8266 una scansione interrompe WiFi.begin() impedendo di collegarsi al router!
        return false;
    }

    // Scansione mirata sul singolo SSID SENZA associarsi al Router!
#if defined(ESP32)
    float prevTx = sCurrentTxDbm;
    setTxPowerDbm(20.0f); // Usa sempre massima potenza (step 80 = 20.0 dBm) durante lo scan per router lontani
    int16_t n = WiFi.scanNetworks(false, false, false, 320, 0, routerSsid);
    if (prevTx > 0.0f && prevTx < 19.5f) {
        setTxPowerDbm(prevTx);
    }
#elif defined(ESP8266)
    int8_t n = WiFi.scanNetworks(false, false, 0, reinterpret_cast<uint8_t*>(const_cast<char*>(routerSsid)));
#endif

    bool found = false;
    int8_t bestRssi = -127;
    uint8_t bestCh = 1;

    for (int i = 0; i < n; ++i) {
        if (WiFi.SSID(i) == routerSsid) {
            int32_t r = WiFi.RSSI(i);
            if (!found || r > bestRssi) {
                bestRssi = static_cast<int8_t>(r);
                bestCh   = static_cast<uint8_t>(WiFi.channel(i));
                found = true;
            }
        }
    }
    WiFi.scanDelete();

    // Ripristina immediatamente il canale operativo ESP-NOW
    uint8_t targetCh = (restoreChannelAfterScan >= 1 && restoreChannelAfterScan <= 13)
                           ? restoreChannelAfterScan
                           : (found ? bestCh : sCurrentChannel);
    setChannel(targetCh);

    if (found) {
        outRssi = bestRssi;
        outChannel = bestCh;
    }
    return found;
}

void ClusterRadioHal::connectToRouter(const char* ssid, const char* password, const char* hostname,
                                      bool maxTxPower, bool enableModemSleep, bool forceLongRange11bg) {
    (void)forceLongRange11bg;
#if defined(ESP8266)
    // Da Leader ci associamo al router: spegniamo il SoftAP nascosto usato in modalita' Follower
    if ((WiFi.getMode() & WIFI_AP) != 0) {
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
    }
#elif defined(ESP32)
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    // Mantieni 802.11b/g/n attivo (richiesto dai router TP-Link moderni e da HT40/WPA2, altrimenti fallisce con stato=5!)
    // ma forza larghezza di banda HT20 (20 MHz invece di 40 MHz -> dimezza il rumore di fondo guadagnando +3 dB SNR!)
    // e aumenta il timeout beacon da 6s a 16s per non cadere mai su segnali al limite (-90..-95 dBm).
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_wifi_set_inactive_time(WIFI_IF_STA, 16);
#endif
    if (hostname && hostname[0] != '\0') {
        WiFi.setHostname(hostname);
    }
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid, password);

#if defined(ESP32)
    esp_wifi_set_ps(enableModemSleep ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
#elif defined(ESP8266)
    WiFi.setSleepMode(enableModemSleep ? WIFI_MODEM_SLEEP : WIFI_NONE_SLEEP);
#endif
    float targetTx = (sCurrentTxDbm > 0.0f) ? sCurrentTxDbm : (maxTxPower ? 20.0f : 13.5f);
    sCurrentTxDbm = -1.0f;
    setTxPowerDbm(targetTx);
}

void ClusterRadioHal::disconnectFromRouterKeepEspNow(uint8_t keepChannel) {
    float preserveTx = (sCurrentTxDbm > 0.0f) ? sCurrentTxDbm : 17.0f;
    WiFi.setAutoReconnect(false);
    // wifioff = false mantiene accesa la radio 802.11 per ESP-NOW staccandosi dall'Access Point!
    WiFi.disconnect(false);
#if defined(ESP32)
    delay(45);
    WiFi.mode(WIFI_STA);
    esp_wifi_set_ps(WIFI_PS_NONE);
#elif defined(ESP8266)
    // FIX: su ESP8266 WiFi.disconnect(false) (soprattutto se chiamato mentre WiFi.begin() sta ancora
    // cercando l'AP) fa intervenire in modo asincrono il driver NonOS e in puro WIFI_STA disconnesso
    // il baseband non riceve i broadcast ESP-NOW. Riattiviamo WIFI_AP_STA nascosto sul canale!
    delay(25);
    uint8_t ch = (keepChannel >= 1 && keepChannel <= 13) ? keepChannel : sCurrentChannel;
    sCurrentChannel = ch;
    esp8266EnableEspNowRxAp(ch);
    if (sEspNowReady) {
        esp_now_deinit();
        sEspNowReady = false;
    }
    if (esp_now_init() == 0) {
        esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
        esp_now_register_recv_cb(onEsp8266Recv);
        sEspNowReady = true;
    }
#endif
    sCurrentTxDbm = -1.0f;
    setTxPowerDbm(preserveTx);
    if (keepChannel >= 1 && keepChannel <= 13) {
        setChannel(keepChannel);
    }
    ensureBroadcastPeer();
}

bool ClusterRadioHal::isRouterConnected() {
    return (WiFi.status() == WL_CONNECTED);
}

void ClusterRadioHal::enterDeepSleep(uint32_t durationSec) {
#if defined(ESP32)
    if (sEspNowReady) {
        esp_now_deinit();
        sEspNowReady = false;
    }
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(durationSec) * 1000000ULL);
    esp_deep_sleep_start();
#elif defined(ESP8266)
    if (sEspNowReady) {
        esp_now_deinit();
        sEspNowReady = false;
    }
    ESP.deepSleep(static_cast<uint64_t>(durationSec) * 1000000ULL);
#endif
}

} // namespace esphacluster
