#ifndef ESP_HA_CLUSTER_H
#define ESP_HA_CLUSTER_H

#include <Arduino.h>
#include "ClusterProtocol.h"
#include "ClusterStorage.h"
#include "ClusterCrypto.h"
#include "ClusterRadioHal.h"

namespace esphacluster {

enum NodeRole : uint8_t {
    CLUSTER_ROLE_GATEWAY      = 0, // Alimentato a corrente: partecipa a Elezione Leader, Relay Multi-Hop e Bridge HA
    CLUSTER_ROLE_BATTERY_LEAF = 1  // Alimentato a batteria: solo ESP-NOW + Deep Sleep + Mailbox comandi HA
};

enum GatewayElectionState : uint8_t {
    GW_STATE_LEAF_ONLY = 0,
    GW_STATE_DISCOVERY = 1,
    GW_STATE_CANDIDATE = 2,
    GW_STATE_FOLLOWER  = 3,
    GW_STATE_LEADER    = 4
};

// Callback per entita' semplici (Switch, Number, Button) comandate da Home Assistant
typedef void (*EntityCommandCallback)(uint8_t entityIndex, const char* key, int32_t scaledValue);

// Callback per Tunnel MQTT trasparente (usato da Gateway avanzati come PortaGalline)
typedef void (*MqttTunnelCmdCallback)(const char* topic, const char* payload);
typedef void (*MqttTunnelRediscoverCallback)();

struct ClusterConfig {
    const char* nodeName               = "NodoESP";
    NodeRole    role                   = CLUSTER_ROLE_GATEWAY;
    uint8_t     networkId              = 0x42;
    const char* installPassphrase      = "CambiaQuestaChiaveSegreta2026!";

    // Sicurezza Pairing:
    // - autoTrustGatewaysWithPassphrase = true: i tuoi Gateway con la stessa installPassphrase si riconoscono
    //   subito tra loro senza bloccarti al primo avvio (a meno che non vengano revocati da HA).
    // - requireHaPairingForLeafNodes = true: i nuovi sensori richiedono di premere "Abilita Pairing (60s)"
    //   su Home Assistant per ricevere una chiave univoca a 256-bit ed entrare in Whitelist!
    bool        autoTrustGatewaysWithPassphrase = true;
    bool        requireHaPairingForLeafNodes    = true;

    // Configurazione Wi-Fi Router (usata SOLO dai Gateway; ignorata dai Nodi a Batteria!)
    const char* wifiSsid               = "";
    const char* wifiPassword           = "";
    const char* wifiHostname           = "esp-ha-gateway";
    bool        maxTxPower             = true;
    bool        adaptiveTxPower        = true; // Adatta dinamicamente la potenza TX (8.5..20.5 dBm) in base a RSSI Wi-Fi o qualita' link ESP-NOW
    bool        enableModemSleep       = true;

    // Configurazione Broker MQTT Home Assistant (connesso SOLO dal Gateway Leader eletto!)
    const char* mqttHost               = "";
    uint16_t    mqttPort               = 1883;
    const char* mqttUser               = "";
    const char* mqttPassword           = "";
    const char* haDiscoveryPrefix      = "homeassistant";
    const char* clusterTopicPrefix     = "esphacluster";

    // Server NTP per richieste on-demand (usato dal Leader anche per servire i Gateway Follower via ESP-NOW)
    const char* ntpServer1             = "pool.ntp.org";
    const char* ntpServer2             = "time.google.com";
    const char* timezonePosix          = "CET-1CEST,M3.5.0/2,M10.5.0/3";
};

class EspHaCluster {
public:
    EspHaCluster();

    // Inizializza radio, chiavi crittografiche, identita' e stato del nodo
    bool begin(const ClusterConfig& cfg);

    // Ciclo principale non-bloccante (chiamare ogni 10..50ms in un Task FreeRTOS o nel loop() Arduino)
    void loop();

    // ========================================================================
    // STATO DEL CLUSTER E DIAGNOSTICA
    // ========================================================================
    uint32_t             getLocalNodeId() const      { return _localNodeId; }
    GatewayElectionState getGatewayState() const     { return _gwState; }
    bool                 isLeader() const            { return _gwState == GW_STATE_LEADER; }
    bool                 isFollower() const          { return _gwState == GW_STATE_FOLLOWER; }
    uint32_t             getActiveLeaderId() const   { return _currentLeaderId; }
    const char*          getActiveLeaderName() const { return _currentLeaderName; }
    uint16_t             getLocalLeaderScore() const { return _localScore; }
    int8_t               getRouterRssiEma() const       { return _routerRssiEma; }
    uint8_t              getPeerLinkQualityPct() const  { return _peerLinkQualityPct; }
    uint8_t              getRadioChannel() const        { return _clusterChannel; }
    float                getCurrentTxPowerDbm() const   { return ClusterRadioHal::getCurrentTxPowerDbm(); }
    bool                 isPaired() const;

    // Restituisce true se il nodo puo' comunicare con Home Assistant
    // (o perche' siamo il Leader connesso a MQTT, o perche' siamo Follower e il Leader attivo e' connesso a MQTT!)
    bool                 isHaReachable() const;

    // Ultimo epoch UTC noto nel cluster (0 se non disponibile)
    uint32_t             getClusterUnixEpoch() const;

    // ========================================================================
    // API 1: ENTITA' COMPATTE (PER NUOVI GATEWAY E SENSORI A BATTERIA IN 15 RIGHE)
    // ========================================================================
    uint8_t addSensor(const char* key, const char* name, const char* devClass = "", const char* unit = "");
    uint8_t addBinarySensor(const char* key, const char* name, const char* devClass = "");
    uint8_t addSwitch(const char* key, const char* name, EntityCommandCallback cb = nullptr);
    uint8_t addNumber(const char* key, const char* name, int16_t minVal, int16_t maxVal,
                      const char* unit = "", EntityCommandCallback cb = nullptr);
    uint8_t addButton(const char* key, const char* name, EntityCommandCallback cb = nullptr);

    void setSensorFloat(uint8_t entityIdx, float value);
    void setBinaryState(uint8_t entityIdx, bool active);
    void setSwitchState(uint8_t entityIdx, bool on);
    void setNumberValue(uint8_t entityIdx, int16_t value);
    void setBatteryStatus(uint8_t percent, uint16_t millivolts = 0);

    // Esegue il Pairing sicuro se il nodo non possiede ancora una NODE_KEY (attende apertura finestra 60s su HA)
    bool ensurePairedBlocking(uint32_t timeoutMs = 30000);

    // Invia la definizione delle entita' compatte + tutti i valori attuali in un lampo via ESP-NOW
    // (Se waitForAckMailbox = true, attende ~35ms l'ACK del Gateway ed esegue eventuali comandi HA in coda!)
    bool pushCompactTelemetry(bool sendSchemaToo = false, bool waitForAckMailbox = true, uint32_t ackTimeoutMs = 45);

    // Ciclo completo per Nodi a Batteria: Pairing/Discovery canale se necessario -> Invio Telemetria ->
    // Ricezione eventuale comando HA nell'ACK -> Deep Sleep immediato (~20-35 ms totali sveglio!)
    void sendTelemetryAndDeepSleep(uint32_t sleepSeconds);

    // ========================================================================
    // API 2: TUNNEL MQTT TRASPARENTE + NTP REMOTO (PER GATEWAY AVANZATI ES. PORTAGALLINE)
    // ========================================================================
    void registerCustomMqttTunnel(const char* cmdTopicFilter,
                                  const char* availabilityTopic,
                                  MqttTunnelCmdCallback onCommandCb,
                                  MqttTunnelRediscoverCallback onHaReconnectCb = nullptr);

    // Pubblica un messaggio MQTT:
    // - Se questo Gateway e' LEADER -> pubblica direttamente sul broker MQTT
    // - Se questo Gateway e' FOLLOWER -> cifra, frammenta e invia via ESP-NOW Multi-Hop al Leader che lo pubblica!
    bool publishCustomMqtt(const char* topic, const char* payload, bool retained = true);

    // Richiede l'ora esatta UTC tramite NTP one-shot:
    // - Se questo Gateway e' LEADER -> interroga il server NTP direttamente
    // - Se questo Gateway e' FOLLOWER (scollegato dal router!) -> chiede via ESP-NOW cifrato al Leader
    //   di interrogare l'NTP e restituirgli l'epoch UTC esatto!
    bool requestClusterNtpEpoch(uint32_t& outUnixEpochUtc, uint32_t timeoutMs = 9500);

    // Permette al nodo (es. PortaGalline dotata di chip RTC DS3231!) di fornire l'epoch UTC al cluster
    void setLocalReferenceEpoch(uint32_t unixEpochUtc);

    // Callback interna usata da PubSubClient
    void _handleRawMqttCallback(char* topic, uint8_t* payload, unsigned int length);

private:
#if defined(ESP32)
    static const size_t MAX_LOCAL_ENTITIES = 16;
    static const size_t DEDUP_CACHE_SIZE   = 40;
    static const size_t MAX_REMOTE_DEVICES = 16;
    static const size_t MAX_TUNNEL_SLOTS   = 3;
    static const size_t MAX_MAILBOX_ITEMS  = 16;
#else
    static const size_t MAX_LOCAL_ENTITIES = 8;
    static const size_t DEDUP_CACHE_SIZE   = 24;
    static const size_t MAX_REMOTE_DEVICES = 6;
    static const size_t MAX_TUNNEL_SLOTS   = 1;
    static const size_t MAX_MAILBOX_ITEMS  = 6;
#endif

    struct LocalEntitySlot {
        bool                  used;
        CompactEntityDef      def;
        int32_t               currentValue;
        EntityCommandCallback callback;
    };

    struct DedupEntry {
        uint32_t srcNodeId;
        uint32_t seqNonce;
    };

    struct RemoteDeviceState {
        uint32_t         nodeId;
        char             nodeName[20];
        bool             discoveryPublished;
        uint8_t          entityCount;
        CompactEntityDef entities[8];
        int32_t          values[8];
        uint8_t          batteryPct;
        uint16_t         batteryMv;
        int8_t           lastRssi;
        uint32_t         lastSeenMs;
    };

    struct FollowerTunnelReg {
        uint32_t nodeId;
        char     nodeName[20];
        char     cmdFilter[48];
        char     availTopic[48];
        uint32_t lastSeenMs;
    };

    struct TunnelReassemblySlot {
        uint32_t srcNodeId;
        uint16_t transferId;
        uint8_t  totalChunks;
        uint8_t  receivedMask;
        uint8_t  retained;
        uint32_t startedMs;
        char     topic[56];
        size_t   totalLen;
        uint8_t  buffer[1200];
    };

    struct MailboxEntry {
        bool     active;
        uint32_t dstNodeId;
        uint8_t  entityIndex;
        int32_t  scaledValue;
    };

    ClusterConfig         _cfg;
    uint8_t               _localMac[6];
    uint32_t              _localNodeId;
    uint8_t               _installKey[KEY_LEN];
    uint8_t               _broadcastKey[KEY_LEN];
    LocalIdentityStore    _identity;
    RtcFastState          _rtcFast;
    TrustedNodeRecord     _whitelist[MAX_TRUSTED_NODES];

    GatewayElectionState  _gwState;
    uint8_t               _clusterChannel;
    int8_t                _routerRssiEma;
    uint8_t               _routerRssiJitter;
    bool                  _routerSignalValid;
    uint16_t              _localScore;

    uint32_t              _currentLeaderId;
    uint16_t              _currentLeaderScore;
    bool                  _currentLeaderMqttUp;
    char                  _currentLeaderName[20];
    uint32_t              _lastLeaderHbMs;
    uint32_t              _stateEnteredMs;
    uint32_t              _lastHeartbeatTxMs;
    uint32_t              _lastRouterScanMs;
    uint32_t              _lastWifiAttemptMs;
    uint32_t              _lastMqttAttemptMs;
    uint32_t              _lastClusterDiagPubMs;
    uint32_t              _leaderMqttDownSinceMs;
    uint16_t              _failoverCount;

    // Pairing 60s da Home Assistant
    uint32_t              _pairingWindowEndMs;
    char                  _lastPairingEvent[72];

    // Sincronizzazione oraria cluster
    uint32_t              _refBaseEpoch;
    uint32_t              _refBaseMillis;
    volatile bool         _pendingTimeRsp;
    uint32_t              _receivedTimeRspEpoch;
    bool                  _receivedTimeRspOk;

    // Entita' locali & stato batteria
    LocalEntitySlot       _localEntities[MAX_LOCAL_ENTITIES];
    uint8_t               _localEntityCount;
    uint8_t               _batteryPct;
    uint16_t              _batteryMv;
    volatile bool         _ackReceivedFlag;

    // Tunnel custom locale
    bool                  _hasLocalCustomTunnel;
    char                  _localCmdFilter[48];
    char                  _localAvailTopic[48];
    MqttTunnelCmdCallback _localTunnelCmdCb;
    MqttTunnelRediscoverCallback _localRediscoverCb;
    uint16_t              _nextTunnelTransferId;
    uint32_t              _lastTunnelRegTxMs;
    bool                  _needFollowerRediscover;

    // Discovery canale cluster
    volatile bool         _discoverReplySeen;
    uint8_t               _discoverySweepFails;

    // Qualita' link ESP-NOW verso Peer Leader & Adaptive Zone Leader (Wi-Fi diretto se Peer lontano)
    uint8_t               _peerLinkQualityPct;
    uint32_t              _lastPeerQualityTickMs;
    uint32_t              _zoneLeaderHoldUntilMs;
    uint32_t              _otherLeaderId;
    uint32_t              _otherLeaderLastHbMs;
    uint8_t               _otherLeaderCleanStreak;
    bool                  _leaderTunnelAckSeen;
    uint8_t               _fastTunnelRegLeft;
    bool                  _pendingLeaderRediscover;
    float                 _followerTxDbm;
    uint8_t               _followerLastHopCount;
    uint32_t              _lastAdaptiveTxEvalMs;

    // Tabelle gestite dal Leader / Relay
    DedupEntry            _dedupCache[DEDUP_CACHE_SIZE];
    size_t                _dedupIdx;
    RemoteDeviceState     _remoteDevices[MAX_REMOTE_DEVICES];
    FollowerTunnelReg     _followerTunnels[MAX_REMOTE_DEVICES];
    TunnelReassemblySlot  _reassembly[MAX_TUNNEL_SLOTS];
    MailboxEntry          _mailbox[MAX_MAILBOX_ITEMS];

    // Metodi privati interni
    uint32_t nextSeqNonce();
    void     updateLocalLeaderScore();
    bool     isLocalCandidateBetterThan(uint16_t otherScore, bool otherIsEsp32, uint32_t otherNodeId, bool otherHasStickyBonus) const;

    bool     sendEncryptedPacket(PacketType type, uint32_t dstNodeId, KeySlot keySlot,
                                 const uint8_t* keyOverride, const void* payload, uint8_t payloadLen,
                                 uint8_t ttl = DEFAULT_MAX_TTL, bool ackReq = false);
    void     processIncomingFrames();
    void     handleDecodedPacket(const FrameHeader& hdr, const uint8_t* plain, uint8_t plainLen,
                                 const uint8_t srcMac[6], int8_t rssi);
    bool     isDuplicatePacket(uint32_t srcNodeId, uint32_t seqNonce);
    void     maybeRelayFrame(const RawRxFrame& raw, const FrameHeader& hdr);

    void     enterLeaderMode();
    void     stepDownToFollower(uint32_t newLeaderId, uint16_t newScore, const char* newName, uint8_t channel);
    void     runGatewayStateMachine();
    void     runLeaderMqttLoop();
    void     publishClusterSupervisorDiscovery();
    void     publishClusterSupervisorState();
    void     publishRemoteDeviceDiscovery(RemoteDeviceState& dev);
    void     publishRemoteDeviceState(const RemoteDeviceState& dev);

    bool     discoverClusterChannelQuick();
    bool     performLocalOneShotNtp(uint32_t& outEpochUtc, uint32_t timeoutMs);
    void     deriveDeterministicGatewayKey(uint32_t nodeId, uint8_t outKey[KEY_LEN]) const;
    void     sendTunnelAck(uint32_t dstNodeId);
    void     updateAdaptiveTxPower();
};

} // namespace esphacluster

#endif // ESP_HA_CLUSTER_H
