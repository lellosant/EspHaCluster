#include "EspHaCluster.h"
#include <PubSubClient.h>
#include <string.h>
#include <time.h>

#if defined(ESP32)
  #include <WiFi.h>
  #include <esp_sntp.h>
  static const bool LOCAL_IS_ESP32 = true;
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <sntp.h>
  static const bool LOCAL_IS_ESP32 = false;
#endif

namespace esphacluster {

static WiFiClient      sClusterWifiClient;
static PubSubClient    sClusterMqtt(sClusterWifiClient);
static EspHaCluster*   sActiveInstance = nullptr;

// Buffer statici condivisi per formattazione JSON MQTT (evitano >1.8 KB sullo stack da 4 KB dell'ESP8266!)
static char            sMqttFmtTopic[140];
static char            sMqttFmtPayload[768];
static char            sMqttFmtExtra[320];

static const uint32_t HEARTBEAT_INTERVAL_MS       = 1000UL;
static const uint32_t LEADER_TIMEOUT_MS           = 10000UL;   // Tollera fino a 9 pacchetti ESP-NOW persi a lunga distanza
static const uint32_t ELECTION_WINDOW_MS          = 600UL;
static const uint32_t DISCOVERY_LISTEN_MS         = 2600UL;
static const uint32_t ROUTER_PASSIVE_SCAN_MS      = 1800000UL; // 30 min su Follower per aggiornare RSSI senza associarsi
static const uint32_t LEADER_MQTT_FAIL_MAX_MS     = 45000UL;   // Se Leader perde Router/MQTT >45s, cede il ruolo (evita ping-pong con Wi-Fi debole)
static const uint32_t PAIRING_DURATION_MS         = 60000UL;   // Finestra Pairing Home Assistant: 60 secondi
static const uint32_t DISCOVER_DWELL_MS           = 80UL;      // Ascolto per canale durante lo sweep (il Leader risponde in ~15-40ms)

static void mqttStaticTrampoline(char* topic, byte* payload, unsigned int length) {
    if (sActiveInstance) {
        sActiveInstance->_handleRawMqttCallback(topic, payload, length);
    }
}

static bool mqttTopicMatchesFilter(const char* filter, const char* topic) {
    if (!filter || !topic) return false;
    while (*filter && *topic) {
        if (*filter == '#') return true;
        if (*filter == '+') {
            filter++;
            while (*topic && *topic != '/') topic++;
            continue;
        }
        if (*filter != *topic) return false;
        filter++;
        topic++;
    }
    if (*filter == '#') return true;
    return (*filter == '\0' && *topic == '\0');
}

EspHaCluster::EspHaCluster()
    : _localNodeId(0),
      _gwState(GW_STATE_DISCOVERY),
      _clusterChannel(1),
      _routerRssiEma(-85),
      _routerRssiJitter(0),
      _routerSignalValid(false),
      _localScore(0),
      _currentLeaderId(0),
      _currentLeaderScore(0),
      _currentLeaderMqttUp(false),
      _lastLeaderHbMs(0),
      _stateEnteredMs(0),
      _lastHeartbeatTxMs(0),
      _lastRouterScanMs(0),
      _lastWifiAttemptMs(0),
      _lastMqttAttemptMs(0),
      _lastClusterDiagPubMs(0),
      _leaderMqttDownSinceMs(0),
      _failoverCount(0),
      _pairingWindowEndMs(0),
      _refBaseEpoch(0),
      _refBaseMillis(0),
      _pendingTimeRsp(false),
      _receivedTimeRspEpoch(0),
      _receivedTimeRspOk(false),
      _localEntityCount(0),
      _batteryPct(255),
      _batteryMv(0),
      _ackReceivedFlag(false),
      _hasLocalCustomTunnel(false),
      _localTunnelCmdCb(nullptr),
      _localRediscoverCb(nullptr),
      _nextTunnelTransferId(1),
      _lastTunnelRegTxMs(0),
      _needFollowerRediscover(false),
      _discoverReplySeen(false),
      _discoverySweepFails(0),
      _peerLinkQualityPct(100),
      _lastPeerQualityTickMs(0),
      _zoneLeaderHoldUntilMs(0),
      _otherLeaderId(0),
      _otherLeaderLastHbMs(0),
      _otherLeaderCleanStreak(0),
      _leaderTunnelAckSeen(false),
      _fastTunnelRegLeft(3),
      _pendingLeaderRediscover(false),
      _followerTxDbm(16.5f),
      _followerLastHopCount(0),
      _lastAdaptiveTxEvalMs(0),
      _dedupIdx(0) {
    memset(_localMac, 0, sizeof(_localMac));
    memset(_currentLeaderName, 0, sizeof(_currentLeaderName));
    snprintf(_lastPairingEvent, sizeof(_lastPairingEvent), "Nessun evento recente");
    memset(_localEntities, 0, sizeof(_localEntities));
    memset(_localCmdFilter, 0, sizeof(_localCmdFilter));
    memset(_localAvailTopic, 0, sizeof(_localAvailTopic));
    memset(_dedupCache, 0, sizeof(_dedupCache));
    memset(_remoteDevices, 0, sizeof(_remoteDevices));
    memset(_followerTunnels, 0, sizeof(_followerTunnels));
    memset(_reassembly, 0, sizeof(_reassembly));
    memset(_mailbox, 0, sizeof(_mailbox));
}

void EspHaCluster::deriveDeterministicGatewayKey(uint32_t nodeId, uint8_t outKey[KEY_LEN]) const {
    char seed[128];
    int n = snprintf(seed, sizeof(seed), "EspHaCluster-GWKEY:%u:%08lX:%s",
                     _cfg.networkId, static_cast<unsigned long>(nodeId),
                     _cfg.installPassphrase ? _cfg.installPassphrase : "");
    ClusterCrypto::sha256(reinterpret_cast<const uint8_t*>(seed), (n > 0) ? static_cast<size_t>(n) : 0, outKey);
}

bool EspHaCluster::begin(const ClusterConfig& cfg) {
    _cfg = cfg;
    sActiveInstance = this;

    ClusterStorage::begin();
    ClusterStorage::loadOrInitIdentity(_identity, _rtcFast);
    ClusterStorage::loadWhitelist(_whitelist);

    if (!ClusterCrypto::selfTestRfc8439()) {
        Serial.println("[CLUSTER-ERR] RFC 8439 ChaCha20-Poly1305 self-test FAILED!");
        return false;
    }

    if (!ClusterRadioHal::initRadio(_cfg.maxTxPower, _cfg.enableModemSleep)) {
        return false;
    }

    ClusterRadioHal::getLocalMacAndId(_localMac, _localNodeId);
    ClusterCrypto::deriveNetworkKeys(_cfg.installPassphrase, _cfg.networkId, _installKey, _broadcastKey);

    // Se siamo un Gateway con autoTrustGatewaysWithPassphrase, deriviamo SEMPRE la chiave deterministica
    // dalla Passphrase + NetworkId attuali: se in Flash/NVS era rimasta una chiave vecchia (es. dopo cambio
    // CLUSTER_NETWORK_ID o CLUSTER_PASSPHRASE in config.h), la aggiorniamo automaticamente!
    if (_cfg.role == CLUSTER_ROLE_GATEWAY) {
        if (_cfg.autoTrustGatewaysWithPassphrase) {
            uint8_t gwKey[KEY_LEN];
            deriveDeterministicGatewayKey(_localNodeId, gwKey);
            if (!_identity.hasAssignedNodeKey || memcmp(_identity.ownNodeKey, gwKey, KEY_LEN) != 0) {
                ClusterStorage::saveAssignedNodeKey(gwKey, _identity);
                Serial.println("[CLUSTER] Chiave crittografica Gateway riallineata con NetworkID/Passphrase attuali.");
            }
        }
        if (_identity.hasAssignedNodeKey) {
            ClusterStorage::upsertTrustedNode(_whitelist, _localNodeId, true, _cfg.nodeName, _identity.ownNodeKey);
        }

        // Verifica se questo Gateway possiede credenziali Wi-Fi (altrimenti opera come Gateway Relay/Follower puro SENZA Wi-Fi!)
        bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                             _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');

        int8_t initRssi = -98;
        uint8_t initCh  = (_rtcFast.wifiChannel >= 1 && _rtcFast.wifiChannel <= 13) ? _rtcFast.wifiChannel : 1;
        if (hasWifiCreds && ClusterRadioHal::measureRouterSignal(_cfg.wifiSsid, false, initRssi, initCh, 0)) {
            _routerRssiEma     = initRssi;
            _routerRssiJitter  = 0;
            _routerSignalValid = true;
            _clusterChannel    = initCh;
            _rtcFast.wifiChannel = initCh;
            ClusterStorage::saveRtcFastState(_rtcFast);
        } else {
            _routerSignalValid = false;
            _routerRssiEma     = -98;
            _clusterChannel    = initCh;
            ClusterRadioHal::setChannel(_clusterChannel);
            // Cerca automaticamente il canale ESP-NOW degli altri Gateway attivi (anche senza Wi-Fi!)
            discoverClusterChannelQuick();
        }

        updateLocalLeaderScore();
        _lastRouterScanMs = millis();

        sClusterMqtt.setServer(_cfg.mqttHost, _cfg.mqttPort);
        sClusterMqtt.setBufferSize(1536);
        sClusterMqtt.setKeepAlive(25);
        sClusterMqtt.setCallback(mqttStaticTrampoline);

        _gwState = GW_STATE_DISCOVERY;
        _stateEnteredMs = millis();
        updateAdaptiveTxPower();
        Serial.printf("[CLUSTER] Gateway '%s' [ID %08lX] avviato su Canale %u | RSSI Router: %d dBm | Score: %u | TX: %.1f dBm\n",
                      _cfg.nodeName, static_cast<unsigned long>(_localNodeId),
                      _clusterChannel, _routerRssiEma, _localScore, getCurrentTxPowerDbm());
    } else {
        // Nodo a Batteria (Leaf): usa subito il canale salvato in RTC RAM senza scansione Wi-Fi!
        _gwState = GW_STATE_LEAF_ONLY;
        updateAdaptiveTxPower();
        if (_rtcFast.wifiChannel >= 1 && _rtcFast.wifiChannel <= 13) {
            _clusterChannel = _rtcFast.wifiChannel;
            ClusterRadioHal::setChannel(_clusterChannel);
        } else {
            discoverClusterChannelQuick();
        }
    }

    return true;
}

uint32_t EspHaCluster::nextSeqNonce() {
    _rtcFast.seqNonce++;
    if (_rtcFast.seqNonce == 0) {
        _rtcFast.bootCount++;
        _identity.bootCount = _rtcFast.bootCount;
        _rtcFast.seqNonce = 1;
    }
    ClusterStorage::saveRtcFastState(_rtcFast);
    return _rtcFast.seqNonce;
}

bool EspHaCluster::isPaired() const {
    if (_identity.hasAssignedNodeKey) return true;
    if (_cfg.role == CLUSTER_ROLE_GATEWAY && _cfg.autoTrustGatewaysWithPassphrase) return true;
    if (_cfg.role == CLUSTER_ROLE_BATTERY_LEAF && !_cfg.requireHaPairingForLeafNodes) return true;
    return false;
}

bool EspHaCluster::isHaReachable() const {
    if (_gwState == GW_STATE_LEADER) {
        return sClusterMqtt.connected();
    }
    if (_gwState == GW_STATE_FOLLOWER) {
        return (_currentLeaderId != 0 && _currentLeaderMqttUp &&
                (millis() - _lastLeaderHbMs) < LEADER_TIMEOUT_MS);
    }
    return false;
}

void EspHaCluster::setLocalReferenceEpoch(uint32_t unixEpochUtc) {
    if (unixEpochUtc > 1700000000UL) {
        _refBaseEpoch  = unixEpochUtc;
        _refBaseMillis = millis();
    }
}

uint32_t EspHaCluster::getClusterUnixEpoch() const {
    if (_refBaseEpoch == 0) return 0;
    return _refBaseEpoch + ((millis() - _refBaseMillis) / 1000UL);
}

void EspHaCluster::updateLocalLeaderScore() {
    bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                         _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');
    if (!hasWifiCreds) {
        _localScore = 0; // Gateway senza Wi-Fi (Relay/Follower puro): non si candida mai a Leader Wi-Fi
        return;
    }
    if (!_routerSignalValid) {
        _localScore = 10; // Segnale router assente: candidabile solo se non esiste nessun altro!
        return;
    }

    // RSSI da -100..-40 dBm -> 0..480 punti
    int rssiClamped = constrain(static_cast<int>(_routerRssiEma), -100, -40);
    int score = (rssiClamped + 100) * 8;

    // Penalita' instabilita' segnale (jitter)
    score -= static_cast<int>(_routerRssiJitter) * 12;

    // Bonus se attualmente Leader con MQTT attivo:
    // Se il segnale Wi-Fi e' al limite della disconnessione (< -86 dBm), riduciamo il bonus isteresi
    // cosi' qualsiasi altro Gateway con segnale migliore puo' subentrare senza ostacoli!
    if (_gwState == GW_STATE_LEADER) {
        if (sClusterMqtt.connected()) {
            score += (_routerRssiEma >= -86) ? 150 : 35;
        } else if (_leaderMqttDownSinceMs != 0 && (millis() - _leaderMqttDownSinceMs) > LEADER_MQTT_FAIL_MAX_MS) {
            score -= 250; // Penalizza pesantemente il Leader che non riesce piu' a raggiungere HA!
        }
    }

    // Bonus architetturale ESP32 (+20 punti: piu' RAM e Dual-Core per fare da Bridge MQTT)
    if (LOCAL_IS_ESP32) {
        score += 20;
    }

    if (score < 5) score = 5;
    if (score > 1000) score = 1000;
    _localScore = static_cast<uint16_t>(score);
}

bool EspHaCluster::isLocalCandidateBetterThan(uint16_t otherScore, bool otherIsEsp32,
                                              uint32_t otherNodeId, bool otherIsEstablishedLeader) const {
    uint16_t effectiveLocal = _localScore;
    uint16_t effectiveOther = otherScore;

    // Se l'altro e' gia' un Leader stabilito con MQTT attivo, richiediamo un margine netto (+55 punti) per scalzarlo
    if (otherIsEstablishedLeader && _gwState != GW_STATE_LEADER) {
        if (effectiveLocal <= effectiveOther + 55) {
            return false;
        }
    }

    if (effectiveLocal != effectiveOther) {
        return (effectiveLocal > effectiveOther);
    }
    if (LOCAL_IS_ESP32 != otherIsEsp32) {
        return LOCAL_IS_ESP32;
    }
    return (_localNodeId > otherNodeId);
}

bool EspHaCluster::sendEncryptedPacket(PacketType type, uint32_t dstNodeId, KeySlot keySlot,
                                       const uint8_t* keyOverride, const void* payload, uint8_t payloadLen,
                                       uint8_t ttl, bool ackReq) {
    if (payloadLen > MAX_CIPHERTEXT_LEN) return false;

    const uint8_t* cryptoKey = _broadcastKey;
    if (keyOverride) {
        cryptoKey = keyOverride;
    } else if (keySlot == KEY_SLOT_INSTALL) {
        cryptoKey = _installKey;
    } else if (keySlot == KEY_SLOT_NODE_KEY) {
        if (_identity.hasAssignedNodeKey) {
            cryptoKey = _identity.ownNodeKey;
        } else {
            cryptoKey = _installKey;
        }
    }

    uint8_t frameBuf[ESPNOW_MAX_FRAME_LEN];
    FrameHeader hdr;
    hdr.magicVer   = PROTOCOL_MAGIC_VER;
    hdr.networkId  = _cfg.networkId;
    hdr.pktType    = static_cast<uint8_t>(type);
    hdr.flags      = makeFrameFlags(ttl, keySlot, ackReq,
                                    _cfg.role == CLUSTER_ROLE_BATTERY_LEAF, LOCAL_IS_ESP32);
    hdr.srcNodeId  = _localNodeId;
    hdr.dstNodeId  = dstNodeId;
    hdr.seqNonce   = nextSeqNonce();
    hdr.bootCount  = _rtcFast.bootCount;
    hdr.hopCount   = 0;
    hdr.payloadLen = payloadLen;

    // Registra subito nella nostra cache deduplica per non auto-rilanciare i nostri pacchetti!
    isDuplicatePacket(hdr.srcNodeId, hdr.seqNonce);

    memcpy(frameBuf, &hdr, sizeof(FrameHeader));
    uint8_t* cipherPtr = frameBuf + sizeof(FrameHeader);
    uint8_t* tagPtr    = cipherPtr + payloadLen;

    ClusterCrypto::encryptAEAD(cryptoKey, hdr,
                               reinterpret_cast<const uint8_t*>(payload), payloadLen,
                               cipherPtr, tagPtr);

    size_t totalFrameLen = sizeof(FrameHeader) + payloadLen + AUTH_TAG_LEN;
    return ClusterRadioHal::sendFrame(nullptr /* broadcast MAC filtrato da dstNodeId per multi-hop */,
                                      frameBuf, totalFrameLen);
}

bool EspHaCluster::isDuplicatePacket(uint32_t srcNodeId, uint32_t seqNonce) {
    for (size_t i = 0; i < DEDUP_CACHE_SIZE; ++i) {
        if (_dedupCache[i].srcNodeId == srcNodeId && _dedupCache[i].seqNonce == seqNonce) {
            return true;
        }
    }
    _dedupCache[_dedupIdx].srcNodeId = srcNodeId;
    _dedupCache[_dedupIdx].seqNonce  = seqNonce;
    _dedupIdx = (_dedupIdx + 1) % DEDUP_CACHE_SIZE;
    return false;
}

void EspHaCluster::maybeRelayFrame(const RawRxFrame& raw, const FrameHeader& hdr) {
    // Solo i Gateway attivi rilanciano pacchetti Multi-Hop (mai i nodi a batteria!)
    if (_cfg.role != CLUSTER_ROLE_GATEWAY) return;
    if (hdr.srcNodeId == _localNodeId) return;
    if (hdr.dstNodeId == _localNodeId) return; // Era destinato esclusivamente a noi!
    if (hdr.dstNodeId == NODE_ID_LEADER && _gwState == GW_STATE_LEADER) return; // Arrivato al Leader!

    uint8_t ttl = getFrameTtl(hdr.flags);
    if (ttl == 0) return;

    // Copia il frame grezzo senza doverlo decifrare/ricifrare (l'AAD normalizza TTL e hopCount!)
    uint8_t relayBuf[ESPNOW_MAX_FRAME_LEN];
    memcpy(relayBuf, raw.data, raw.len);
    FrameHeader* rHdr = reinterpret_cast<FrameHeader*>(relayBuf);
    setFrameTtl(rHdr->flags, ttl - 1);
    rHdr->hopCount++;

    ClusterRadioHal::sendFrame(nullptr, relayBuf, raw.len);
}

void EspHaCluster::processIncomingFrames() {
    RawRxFrame raw;
    while (ClusterRadioHal::popReceivedFrame(raw)) {
        if (raw.len < sizeof(FrameHeader) + AUTH_TAG_LEN) continue;

        FrameHeader hdr;
        memcpy(&hdr, raw.data, sizeof(FrameHeader));
        if (hdr.magicVer != PROTOCOL_MAGIC_VER || hdr.networkId != _cfg.networkId) continue;
        if (sizeof(FrameHeader) + hdr.payloadLen + AUTH_TAG_LEN != raw.len) continue;
        if (hdr.srcNodeId == _localNodeId) continue;

        // Scarta duplicati gia' visti nel mesh Multi-Hop
        if (isDuplicatePacket(hdr.srcNodeId, hdr.seqNonce)) continue;

        // Controlla se questo nodo e' stato esplicitamente REVOCATO/BANNATO da Home Assistant!
        TrustedNodeRecord* senderRec = ClusterStorage::findNode(_whitelist, hdr.srcNodeId);
        if (senderRec && senderRec->revoked) {
            continue;
        }

        // Selezione chiave per verifica AEAD
        KeySlot slot = getFrameKeySlot(hdr.flags);
        const uint8_t* verifyKey = nullptr;
        uint8_t derivedTempKey[KEY_LEN];

        if (slot == KEY_SLOT_BROADCAST) {
            verifyKey = _broadcastKey;
        } else if (slot == KEY_SLOT_INSTALL) {
            verifyKey = _installKey;
        } else if (slot == KEY_SLOT_NODE_KEY) {
            if (hdr.dstNodeId == _localNodeId && _identity.hasAssignedNodeKey) {
                // Pacchetto cifrato dal Leader verso la NOSTRA chiave personale (es. ACK/Comando)
                verifyKey = _identity.ownNodeKey;
            } else if (senderRec && !senderRec->revoked) {
                verifyKey = senderRec->nodeKey;
            } else if (_cfg.autoTrustGatewaysWithPassphrase && !getFrameIsBattery(hdr.flags)) {
                // Auto-trust tra Gateway fratelli che condividono la stessa passphrase
                deriveDeterministicGatewayKey(hdr.srcNodeId, derivedTempKey);
                verifyKey = derivedTempKey;
            } else if (!_cfg.requireHaPairingForLeafNodes) {
                verifyKey = _installKey;
            }
        }

        // Se siamo un Gateway Follower e il pacchetto non e' per noi (es. sensore a batteria cifrato con la sua chiave
        // o in viaggio verso il Leader), rilanciamolo comunque in Multi-Hop!
        bool addressedToUs = (hdr.dstNodeId == _localNodeId ||
                              hdr.dstNodeId == NODE_ID_BROADCAST ||
                              (hdr.dstNodeId == NODE_ID_LEADER && _gwState == GW_STATE_LEADER));

        if (!addressedToUs) {
            maybeRelayFrame(raw, hdr);
            continue;
        }

        if (!verifyKey) {
            // Segnala su HA che un nodo sconosciuto sta cercando di parlare mentre non e' in Whitelist!
            if (_gwState == GW_STATE_LEADER) {
                snprintf(_lastPairingEvent, sizeof(_lastPairingEvent),
                         "Nodo %08lX non accoppiato (apri Pairing 60s)",
                         static_cast<unsigned long>(hdr.srcNodeId));
            }
            continue;
        }

        uint8_t plainBuf[MAX_CIPHERTEXT_LEN];
        const uint8_t* cipherPtr = raw.data + sizeof(FrameHeader);
        const uint8_t* tagPtr    = cipherPtr + hdr.payloadLen;

        bool usedFallbackDerivedKey = false;
        if (!ClusterCrypto::decryptAEAD(verifyKey, hdr, cipherPtr, hdr.payloadLen, tagPtr, plainBuf)) {
            // Auto-riparazione se un Gateway fratello ha aggiornato la chiave deterministica rispetto alla vecchia cache Whitelist
            if (slot == KEY_SLOT_NODE_KEY && senderRec && !senderRec->revoked &&
                _cfg.autoTrustGatewaysWithPassphrase && !getFrameIsBattery(hdr.flags)) {
                deriveDeterministicGatewayKey(hdr.srcNodeId, derivedTempKey);
                if (ClusterCrypto::decryptAEAD(derivedTempKey, hdr, cipherPtr, hdr.payloadLen, tagPtr, plainBuf)) {
                    ClusterStorage::upsertTrustedNode(_whitelist, hdr.srcNodeId, true, senderRec->nodeName, derivedTempKey);
                    senderRec = ClusterStorage::findNode(_whitelist, hdr.srcNodeId);
                    usedFallbackDerivedKey = true;
                } else {
                    continue;
                }
            } else {
                continue; // Tag crittografico invalido -> pacchetto contraffatto o altra chiave!
            }
        }
        (void)usedFallbackDerivedKey;

        // Se era un Gateway auto-trusted non ancora salvato in Whitelist, registriamolo e verifichiamo Anti-Replay
        if (!senderRec && verifyKey == derivedTempKey) {
            ClusterStorage::upsertTrustedNode(_whitelist, hdr.srcNodeId, true, "GatewayPeer", derivedTempKey);
            senderRec = ClusterStorage::findNode(_whitelist, hdr.srcNodeId);
        }

        if (senderRec && hdr.pktType != PKT_DISCOVER_PROBE && hdr.pktType != PKT_PAIR_REQUEST) {
            if (!ClusterStorage::checkAndUpdateAntiReplay(*senderRec, hdr.bootCount, hdr.seqNonce)) {
                continue; // Replay attack bloccato!
            }
            senderRec->lastSeenMs = millis();
            senderRec->lastRssi   = raw.rssi;
        }

        // Se era un broadcast di cluster (es. Heartbeat Leader o Whitelist Sync), rilanciamolo anche ai nodi piu' lontani!
        if (hdr.dstNodeId == NODE_ID_BROADCAST) {
            maybeRelayFrame(raw, hdr);
        }

        handleDecodedPacket(hdr, plainBuf, hdr.payloadLen, raw.srcMac, raw.rssi);
    }
}

void EspHaCluster::handleDecodedPacket(const FrameHeader& hdr, const uint8_t* plain, uint8_t plainLen,
                                       const uint8_t srcMac[6], int8_t rssi) {
    (void)srcMac;
    switch (static_cast<PacketType>(hdr.pktType)) {

        case PKT_DISCOVER_PROBE: {
            bool leaderAlive = (_gwState == GW_STATE_LEADER) ||
                               (_gwState == GW_STATE_FOLLOWER && _currentLeaderId != 0 &&
                                (millis() - _lastLeaderHbMs) < LEADER_TIMEOUT_MS);
            if (_cfg.role == CLUSTER_ROLE_GATEWAY && leaderAlive) {
                PayloadDiscoverReply rep;
                rep.wifiChannel  = _clusterChannel;
                rep.leaderNodeId = (_gwState == GW_STATE_LEADER) ? _localNodeId : _currentLeaderId;
                rep.leaderScore  = (_gwState == GW_STATE_LEADER) ? _localScore : _currentLeaderScore;
                sendEncryptedPacket(PKT_DISCOVER_REPLY, hdr.srcNodeId, KEY_SLOT_BROADCAST, nullptr,
                                    &rep, sizeof(rep), DEFAULT_MAX_TTL, false);
            }
            break;
        }

        case PKT_DISCOVER_REPLY: {
            if (plainLen >= sizeof(PayloadDiscoverReply)) {
                PayloadDiscoverReply rep;
                memcpy(&rep, plain, sizeof(rep));
                if (rep.wifiChannel >= 1 && rep.wifiChannel <= 13) {
                    _clusterChannel = rep.wifiChannel;
                    _rtcFast.wifiChannel = rep.wifiChannel;
                    ClusterStorage::saveRtcFastState(_rtcFast);
                    ClusterRadioHal::setChannel(_clusterChannel);
                }
                _currentLeaderId    = rep.leaderNodeId;
                _currentLeaderScore = rep.leaderScore;
                _discoverReplySeen  = true;

                bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                                     _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');
                bool localWifiIsGood = (hasWifiCreds && _routerSignalValid && _routerRssiEma >= -80);

                // Se siamo un Gateway in cerca del cluster e abbiamo trovato un Leader attivo migliore,
                // agganciamoci SUBITO come FOLLOWER senza rischiare di eleggerci Leader con Score 10!
                if (_cfg.role == CLUSTER_ROLE_GATEWAY && _gwState == GW_STATE_DISCOVERY &&
                    rep.leaderNodeId != 0 && rep.leaderNodeId != _localNodeId &&
                    (!localWifiIsGood || rep.leaderScore >= _localScore)) {
                    stepDownToFollower(rep.leaderNodeId, rep.leaderScore, "ClusterLeader", rep.wifiChannel);
                }
            }
            break;
        }

        case PKT_LEADER_HEARTBEAT: {
            if (plainLen < sizeof(PayloadHeartbeat)) break;
            PayloadHeartbeat hb;
            memcpy(&hb, plain, sizeof(hb));

            if (hb.unixEpochUtc > 1700000000UL && _refBaseEpoch == 0) {
                setLocalReferenceEpoch(hb.unixEpochUtc);
            }

            if (_cfg.role != CLUSTER_ROLE_GATEWAY) break;

            // Un Heartbeat valido ricevuto durante lo sweep significa: canale e Leader trovati!
            _discoverReplySeen = true;

            uint32_t nowMs = millis();
            bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                                 _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');
            bool localWifiIsGood = (hasWifiCreds && _routerSignalValid && _routerRssiEma >= -80);
            bool otherIsEsp32 = getFrameIsEsp32(hdr.flags);

            if (_gwState == GW_STATE_LEADER) {
                // Risoluzione Anti-Split-Brain con supporto Adaptive Zone Leader:
                // - Se il nostro Wi-Fi/MQTT e' giu' o debole (< -80 dBm), cediamo subito a un Leader migliore.
                // - Se invece abbiamo Wi-Fi vicino/forte (>= -80 dBm) e MQTT connesso, cediamo SOLO se l'altro
                //   Leader e' DAVVERO VICINO (hopCount == 0 e 6 Heartbeat consecutivi 1Hz senza perdite!).
                //   Se il peer e' lontano/dietro muri, restiamo connessi direttamente al Wi-Fi (Zone Leader)!
                if (!isLocalCandidateBetterThan(hb.leaderScore, otherIsEsp32, hdr.srcNodeId, false)) {
                    if (hdr.hopCount == 0 && hdr.srcNodeId == _otherLeaderId &&
                        (nowMs - _otherLeaderLastHbMs) <= 1550UL) {
                        if (_otherLeaderCleanStreak < 20) _otherLeaderCleanStreak++;
                    } else {
                        _otherLeaderId = hdr.srcNodeId;
                        _otherLeaderCleanStreak = (hdr.hopCount == 0) ? 1 : 0;
                    }
                    _otherLeaderLastHbMs = nowMs;

                    bool holdActive = (_zoneLeaderHoldUntilMs != 0 &&
                                       static_cast<int32_t>(_zoneLeaderHoldUntilMs - nowMs) > 0 &&
                                       sClusterMqtt.connected());
                    bool peerIsCloseAndSolid = (hdr.hopCount == 0 && _otherLeaderCleanStreak >= 6);
                    bool shouldStepDown = (!localWifiIsGood || !sClusterMqtt.connected())
                                              ? (hb.mqttConnected != 0 || hdr.hopCount == 0)
                                              : (!holdActive && peerIsCloseAndSolid);

                    if (shouldStepDown) {
                        Serial.printf("[CLUSTER] Rilevato Leader migliore e VICINO '%s' [%08lX, Score %u > %u] -> Step-down a FOLLOWER!\n",
                                      hb.leaderName, static_cast<unsigned long>(hdr.srcNodeId), hb.leaderScore, _localScore);
                        stepDownToFollower(hdr.srcNodeId, hb.leaderScore, hb.leaderName, hb.wifiChannel);
                    }
                }
            } else {
                // Se siamo gia' FOLLOWER agganciati a un Zone Leader vicino/stabile (< 1.8s dall'ultimo HB),
                // ignoriamo eventuali Heartbeat sporadici di un altro Zone Leader lontano, ma se il vecchio Leader
                // ha appena fatto step-down (> 1.8s di silenzio) accettiamo subito il nuovo anche in Multi-Hop!
                if (_gwState == GW_STATE_FOLLOWER && _currentLeaderId != 0 && hdr.srcNodeId != _currentLeaderId) {
                    bool currentStillHealthy = ((nowMs - _lastLeaderHbMs) < 1800UL && _peerLinkQualityPct >= 65);
                    bool challengerBetter = (hb.mqttConnected != 0 && hb.leaderScore > (_currentLeaderScore + 40));
                    if (currentStillHealthy && !challengerBetter) {
                        break;
                    }
                }

                bool leaderChanged = (_currentLeaderId != hdr.srcNodeId);
                _followerLastHopCount = hdr.hopCount;
                uint32_t dt = (_lastLeaderHbMs != 0 && nowMs > _lastLeaderHbMs && !leaderChanged)
                                  ? (nowMs - _lastLeaderHbMs)
                                  : 1000UL;
                uint8_t instQ = (hdr.hopCount > 0)
                                    ? 45
                                    : ((dt <= 1550UL) ? 100 : ((dt <= 2600UL) ? 55 : ((dt <= 4000UL) ? 30 : 15)));
                if (leaderChanged) {
                    _peerLinkQualityPct = (hdr.hopCount > 0) ? 55 : 85;
                    _leaderTunnelAckSeen = false;
                } else {
                    _peerLinkQualityPct = static_cast<uint8_t>(
                        (static_cast<uint16_t>(_peerLinkQualityPct) * 3U + instQ) / 4U);
                }

                bool prevLeaderMqttUp = _currentLeaderMqttUp;
                _currentLeaderId     = hdr.srcNodeId;
                _currentLeaderScore  = hb.leaderScore;
                _currentLeaderMqttUp = (hb.mqttConnected != 0);
                strncpy(_currentLeaderName, hb.leaderName, sizeof(_currentLeaderName) - 1);
                _currentLeaderName[sizeof(_currentLeaderName) - 1] = '\0';
                _lastLeaderHbMs      = nowMs;

                // Se Mosquitto si era riavviato (mqttConnected 0 -> 1), forza subito il re-invio di Discovery + Stato!
                if (!prevLeaderMqttUp && _currentLeaderMqttUp && _gwState == GW_STATE_FOLLOWER) {
                    _needFollowerRediscover = true;
                    _lastTunnelRegTxMs = 0;
                    _fastTunnelRegLeft = 3;
                }

                if (hb.wifiChannel >= 1 && hb.wifiChannel <= 13 && hb.wifiChannel != _clusterChannel) {
                    _clusterChannel = hb.wifiChannel;
                    _rtcFast.wifiChannel = hb.wifiChannel;
                    ClusterStorage::saveRtcFastState(_rtcFast);
                    ClusterRadioHal::setChannel(_clusterChannel);
                }

                if (_gwState == GW_STATE_DISCOVERY) {
                    // Se il Leader sentito e' raggiungibile solo in Multi-Hop (lontano) e noi abbiamo Wi-Fi vicino,
                    // NON diventiamo Follower del peer lontano: proseguiamo verso Wi-Fi diretto!
                    bool peerTooFarForGoodWifi = (hdr.hopCount > 0 && localWifiIsGood);
                    if (!peerTooFarForGoodWifi &&
                        (_currentLeaderMqttUp || !isLocalCandidateBetterThan(hb.leaderScore, otherIsEsp32, hdr.srcNodeId, true))) {
                        stepDownToFollower(hdr.srcNodeId, hb.leaderScore, hb.leaderName, hb.wifiChannel);
                    }
                } else if (_gwState == GW_STATE_CANDIDATE) {
                    // Durante un subentro/elezione (CANDIDATE), cedi SOLO se l'altro Leader e' vicino e ha uno Score migliore!
                    bool peerTooFarForGoodWifi = (hdr.hopCount > 0 && localWifiIsGood);
                    if (!peerTooFarForGoodWifi && !isLocalCandidateBetterThan(hb.leaderScore, otherIsEsp32, hdr.srcNodeId, true)) {
                        stepDownToFollower(hdr.srcNodeId, hb.leaderScore, hb.leaderName, hb.wifiChannel);
                    }
                } else if (leaderChanged) {
                    _needFollowerRediscover = true;
                    _lastTunnelRegTxMs = 0;
                    _fastTunnelRegLeft = 3;
                }
            }
            break;
        }

        case PKT_ELECTION_CLAIM: {
            if (_cfg.role != CLUSTER_ROLE_GATEWAY || plainLen < sizeof(PayloadHeartbeat)) break;
            PayloadHeartbeat claim;
            memcpy(&claim, plain, sizeof(claim));
            bool otherIsEsp32 = getFrameIsEsp32(hdr.flags);
            bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                                 _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');
            bool localWifiIsGood = (hasWifiCreds && _routerSignalValid && _routerRssiEma >= -80);

            if (!isLocalCandidateBetterThan(claim.leaderScore, otherIsEsp32, hdr.srcNodeId, _gwState == GW_STATE_LEADER)) {
                if (_gwState == GW_STATE_CANDIDATE) {
                    if (!(hdr.hopCount > 0 && localWifiIsGood)) {
                        stepDownToFollower(hdr.srcNodeId, claim.leaderScore, claim.leaderName, claim.wifiChannel);
                    }
                } else if (_gwState == GW_STATE_LEADER && (!localWifiIsGood || !sClusterMqtt.connected())) {
                    stepDownToFollower(hdr.srcNodeId, claim.leaderScore, claim.leaderName, claim.wifiChannel);
                }
            } else if (_gwState == GW_STATE_LEADER) {
                // Rispondi subito con il nostro Heartbeat autorevole per fermare un candidato piu' debole
                _lastHeartbeatTxMs = 0;
            }
            break;
        }

        case PKT_PAIR_REQUEST: {
            if (_gwState != GW_STATE_LEADER || plainLen < sizeof(PayloadPairRequest)) break;
            PayloadPairRequest req;
            memcpy(&req, plain, sizeof(req));
            req.nodeName[sizeof(req.nodeName) - 1] = '\0';

            bool pairingWindowOpen = (_pairingWindowEndMs != 0 && static_cast<int32_t>(_pairingWindowEndMs - millis()) > 0);
            bool autoAllowed = (req.isGateway && _cfg.autoTrustGatewaysWithPassphrase) ||
                               (!req.isGateway && !_cfg.requireHaPairingForLeafNodes);

            PayloadPairResponse rsp;
            memset(&rsp, 0, sizeof(rsp));
            rsp.assignedChannel = _clusterChannel;

            if (pairingWindowOpen || autoAllowed) {
                uint8_t newNodeKey[KEY_LEN];
                if (req.isGateway && _cfg.autoTrustGatewaysWithPassphrase) {
                    deriveDeterministicGatewayKey(hdr.srcNodeId, newNodeKey);
                } else {
                    ClusterCrypto::generateRandomKey(newNodeKey);
                }

                if (ClusterStorage::upsertTrustedNode(_whitelist, hdr.srcNodeId, req.isGateway != 0, req.nodeName, newNodeKey)) {
                    rsp.accepted = 1;
                    memcpy(rsp.nodeKey, newNodeKey, KEY_LEN);

                    // Propaga subito il nuovo nodo accoppiato a tutti gli altri Gateway Standby!
                    PayloadWhitelistSync syncPkt;
                    memset(&syncPkt, 0, sizeof(syncPkt));
                    syncPkt.action       = 1; // ADD
                    syncPkt.targetNodeId = hdr.srcNodeId;
                    syncPkt.isGateway    = req.isGateway;
                    strncpy(syncPkt.nodeName, req.nodeName, sizeof(syncPkt.nodeName) - 1);
                    memcpy(syncPkt.nodeKey, newNodeKey, KEY_LEN);
                    sendEncryptedPacket(PKT_WHITELIST_SYNC, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                        &syncPkt, sizeof(syncPkt), DEFAULT_MAX_TTL, false);

                    snprintf(_lastPairingEvent, sizeof(_lastPairingEvent),
                             "Accoppiato: %s [%08lX]", req.nodeName, static_cast<unsigned long>(hdr.srcNodeId));
                    Serial.printf("[CLUSTER] PAIRING RIUSCITO per '%s' [%08lX]!\n",
                                  req.nodeName, static_cast<unsigned long>(hdr.srcNodeId));
                    _lastClusterDiagPubMs = 0;
                }
            } else {
                rsp.accepted = 0;
                snprintf(_lastPairingEvent, sizeof(_lastPairingEvent),
                         "Richiesta da %s [%08lX] (Pairing chiuso)",
                         req.nodeName, static_cast<unsigned long>(hdr.srcNodeId));
                _lastClusterDiagPubMs = 0;
            }

            sendEncryptedPacket(PKT_PAIR_RESPONSE, hdr.srcNodeId, KEY_SLOT_INSTALL, nullptr,
                                &rsp, sizeof(rsp), DEFAULT_MAX_TTL, false);
            break;
        }

        case PKT_PAIR_RESPONSE: {
            if (plainLen < sizeof(PayloadPairResponse)) break;
            PayloadPairResponse rsp;
            memcpy(&rsp, plain, sizeof(rsp));
            if (rsp.accepted == 1) {
                ClusterStorage::saveAssignedNodeKey(rsp.nodeKey, _identity);
                if (rsp.assignedChannel >= 1 && rsp.assignedChannel <= 13) {
                    _clusterChannel = rsp.assignedChannel;
                    _rtcFast.wifiChannel = rsp.assignedChannel;
                    ClusterStorage::saveRtcFastState(_rtcFast);
                    ClusterRadioHal::setChannel(_clusterChannel);
                }
                Serial.println("[CLUSTER] Ricevuta NODE_KEY esclusiva a 256 bit: Pairing completato!");
            }
            break;
        }

        case PKT_WHITELIST_SYNC: {
            if (_cfg.role != CLUSTER_ROLE_GATEWAY || plainLen < sizeof(PayloadWhitelistSync)) break;
            PayloadWhitelistSync syncPkt;
            memcpy(&syncPkt, plain, sizeof(syncPkt));
            syncPkt.nodeName[sizeof(syncPkt.nodeName) - 1] = '\0';
            if (syncPkt.action == 1) {
                ClusterStorage::upsertTrustedNode(_whitelist, syncPkt.targetNodeId,
                                                  syncPkt.isGateway != 0, syncPkt.nodeName, syncPkt.nodeKey);
            } else if (syncPkt.action == 2) {
                ClusterStorage::revokeNode(_whitelist, syncPkt.targetNodeId);
            }
            break;
        }

        case PKT_ENTITY_SCHEMA: {
            if (_gwState != GW_STATE_LEADER || plainLen < sizeof(PayloadEntitySchema)) break;
            PayloadEntitySchema sch;
            memcpy(&sch, plain, sizeof(sch));
            sch.nodeName[sizeof(sch.nodeName) - 1] = '\0';

            RemoteDeviceState* dev = nullptr;
            for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                if (_remoteDevices[i].nodeId == hdr.srcNodeId || _remoteDevices[i].nodeId == 0) {
                    dev = &_remoteDevices[i];
                    if (dev->nodeId == 0) {
                        memset(dev, 0, sizeof(RemoteDeviceState));
                        dev->nodeId = hdr.srcNodeId;
                        dev->batteryPct = 255;
                    }
                    break;
                }
            }
            if (!dev) break;

            strncpy(dev->nodeName, sch.nodeName, sizeof(dev->nodeName) - 1);
            for (uint8_t k = 0; k < sch.countInPacket && k < 3; ++k) {
                uint8_t idx = sch.defs[k].entityIndex;
                if (idx < 8) {
                    dev->entities[idx] = sch.defs[k];
                    if (idx + 1 > dev->entityCount) dev->entityCount = idx + 1;
                }
            }
            dev->lastRssi = rssi;
            dev->lastSeenMs = millis();
            dev->discoveryPublished = false;
            if (sClusterMqtt.connected()) {
                publishRemoteDeviceDiscovery(*dev);
            }
            break;
        }

        case PKT_ENTITY_TELEMETRY: {
            if (_gwState != GW_STATE_LEADER || plainLen < 24) break;
            PayloadEntityTelemetry tel;
            memset(&tel, 0, sizeof(tel));
            memcpy(&tel, plain, (plainLen < sizeof(tel)) ? plainLen : sizeof(tel));
            tel.nodeName[sizeof(tel.nodeName) - 1] = '\0';

            RemoteDeviceState* dev = nullptr;
            for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                if (_remoteDevices[i].nodeId == hdr.srcNodeId || _remoteDevices[i].nodeId == 0) {
                    dev = &_remoteDevices[i];
                    if (dev->nodeId == 0) {
                        memset(dev, 0, sizeof(RemoteDeviceState));
                        dev->nodeId = hdr.srcNodeId;
                    }
                    break;
                }
            }

            if (dev) {
                if (tel.nodeName[0] != '\0') {
                    strncpy(dev->nodeName, tel.nodeName, sizeof(dev->nodeName) - 1);
                }
                dev->batteryPct = tel.batteryPct;
                dev->batteryMv  = tel.batteryMv;
                dev->lastRssi   = rssi;
                dev->lastSeenMs = millis();

                uint8_t cnt = (tel.entryCount <= 32) ? tel.entryCount : 32;
                for (uint8_t k = 0; k < cnt; ++k) {
                    uint8_t idx = tel.entries[k].entityIndex;
                    if (idx < 8) {
                        dev->values[idx] = tel.entries[k].scaledValue;
                    }
                }
                if (sClusterMqtt.connected()) {
                    if (!dev->discoveryPublished && dev->entityCount > 0) {
                        publishRemoteDeviceDiscovery(*dev);
                    }
                    publishRemoteDeviceState(*dev);
                }
            }

            // Se il nodo (es. sensore a batteria!) ha chiesto ACK + controllo Mailbox comandi HA:
            if (getFrameAckReq(hdr.flags)) {
                PayloadEntityCommand ackPkt;
                memset(&ackPkt, 0, sizeof(ackPkt));
                ackPkt.unixEpochUtc = getClusterUnixEpoch();

                for (size_t m = 0; m < MAX_MAILBOX_ITEMS; ++m) {
                    if (_mailbox[m].active && _mailbox[m].dstNodeId == hdr.srcNodeId) {
                        ackPkt.hasCommand  = 1;
                        ackPkt.entityIndex = _mailbox[m].entityIndex;
                        ackPkt.scaledValue = _mailbox[m].scaledValue;
                        _mailbox[m].active = false;
                        break;
                    }
                }

                TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, hdr.srcNodeId);
                const uint8_t* replyKey = (rec && !rec->revoked) ? rec->nodeKey : _installKey;
                sendEncryptedPacket(PKT_ACK_MAILBOX, hdr.srcNodeId,
                                    (rec && !rec->revoked) ? KEY_SLOT_NODE_KEY : KEY_SLOT_INSTALL,
                                    replyKey, &ackPkt, sizeof(ackPkt), DEFAULT_MAX_TTL, false);
            }
            break;
        }

        case PKT_ACK_MAILBOX:
        case PKT_ENTITY_CMD: {
            if (plainLen < sizeof(PayloadEntityCommand)) break;
            PayloadEntityCommand cmd;
            memcpy(&cmd, plain, sizeof(cmd));
            _ackReceivedFlag = true;
            if (cmd.unixEpochUtc > 1700000000UL && _refBaseEpoch == 0) {
                setLocalReferenceEpoch(cmd.unixEpochUtc);
            }
            if (cmd.hasCommand && cmd.entityIndex < _localEntityCount && _localEntities[cmd.entityIndex].used) {
                _localEntities[cmd.entityIndex].currentValue = cmd.scaledValue;
                if (_localEntities[cmd.entityIndex].callback) {
                    _localEntities[cmd.entityIndex].callback(
                        cmd.entityIndex, _localEntities[cmd.entityIndex].def.key, cmd.scaledValue);
                }
            }
            break;
        }

        case PKT_TUNNEL_SUB_REG: {
            if (_gwState != GW_STATE_LEADER || plainLen < sizeof(PayloadTunnelSubReg)) break;
            PayloadTunnelSubReg reg;
            memcpy(&reg, plain, sizeof(reg));
            reg.nodeName[sizeof(reg.nodeName) - 1] = '\0';
            reg.cmdTopicFilter[sizeof(reg.cmdTopicFilter) - 1] = '\0';
            reg.availTopic[sizeof(reg.availTopic) - 1] = '\0';

            for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                if (_followerTunnels[i].nodeId == hdr.srcNodeId || _followerTunnels[i].nodeId == 0) {
                    _followerTunnels[i].nodeId = hdr.srcNodeId;
                    strncpy(_followerTunnels[i].nodeName, reg.nodeName, sizeof(_followerTunnels[i].nodeName) - 1);
                    strncpy(_followerTunnels[i].cmdFilter, reg.cmdTopicFilter, sizeof(_followerTunnels[i].cmdFilter) - 1);
                    strncpy(_followerTunnels[i].availTopic, reg.availTopic, sizeof(_followerTunnels[i].availTopic) - 1);
                    _followerTunnels[i].lastSeenMs = millis();
                    if (sClusterMqtt.connected() && reg.cmdTopicFilter[0] != '\0') {
                        sClusterMqtt.subscribe(reg.cmdTopicFilter);
                        if (reg.availTopic[0] != '\0') {
                            sClusterMqtt.publish(reg.availTopic, "online", true);
                        }
                    }
                    break;
                }
            }
            break;
        }

        case PKT_TUNNEL_MQTT_PUB: {
            if (_gwState != GW_STATE_LEADER || plainLen < 62) break;
            PayloadTunnelMqttPub chunk;
            memset(&chunk, 0, sizeof(chunk));
            memcpy(&chunk, plain, (plainLen < sizeof(chunk)) ? plainLen : sizeof(chunk));
            if (chunk.totalChunks == 0 || chunk.totalChunks > 8 || chunk.chunkIndex >= chunk.totalChunks) break;
            if (chunk.dataLen > sizeof(chunk.data)) break;

            // Se e' un messaggio singolo (1 chunk), pubblicalo direttamente senza passare dal buffer di riassemblaggio!
            if (chunk.totalChunks == 1) {
                chunk.topic[sizeof(chunk.topic) - 1] = '\0';
                char singlePayload[152];
                memcpy(singlePayload, chunk.data, chunk.dataLen);
                singlePayload[chunk.dataLen] = '\0';
                if (sClusterMqtt.connected() && chunk.topic[0] != '\0') {
                    sClusterMqtt.publish(chunk.topic, singlePayload, chunk.retained != 0);
                }
                if (getFrameAckReq(hdr.flags)) {
                    sendTunnelAck(hdr.srcNodeId);
                }
                break;
            }

            // Riassemblaggio multi-chunk
            TunnelReassemblySlot* slot = nullptr;
            uint32_t oldestMs = 0xFFFFFFFFUL;
            size_t oldestIdx = 0;

            for (size_t i = 0; i < MAX_TUNNEL_SLOTS; ++i) {
                if (_reassembly[i].srcNodeId == hdr.srcNodeId && _reassembly[i].transferId == chunk.transferId) {
                    slot = &_reassembly[i];
                    break;
                }
                if (_reassembly[i].srcNodeId == 0) {
                    oldestIdx = i;
                    oldestMs = 0;
                } else if (_reassembly[i].startedMs < oldestMs) {
                    oldestMs = _reassembly[i].startedMs;
                    oldestIdx = i;
                }
            }
            if (!slot) {
                slot = &_reassembly[oldestIdx];
                memset(slot, 0, sizeof(TunnelReassemblySlot));
                slot->srcNodeId   = hdr.srcNodeId;
                slot->transferId  = chunk.transferId;
                slot->totalChunks = chunk.totalChunks;
                slot->retained    = chunk.retained;
                slot->startedMs   = millis();
            }

            if (chunk.chunkIndex == 0 && chunk.topic[0] != '\0') {
                strncpy(slot->topic, chunk.topic, sizeof(slot->topic) - 1);
                slot->retained = chunk.retained;
            }

            size_t offset = static_cast<size_t>(chunk.chunkIndex) * TUNNEL_CHUNK_DATA_MAX;
            if (offset + chunk.dataLen < sizeof(slot->buffer)) {
                memcpy(slot->buffer + offset, chunk.data, chunk.dataLen);
                if (offset + chunk.dataLen > slot->totalLen) {
                    slot->totalLen = offset + chunk.dataLen;
                }
                slot->receivedMask |= static_cast<uint8_t>(1U << chunk.chunkIndex);
            }

            uint8_t expectedMask = static_cast<uint8_t>((1U << slot->totalChunks) - 1U);
            if (slot->receivedMask == expectedMask && slot->topic[0] != '\0') {
                slot->buffer[slot->totalLen] = '\0';
                if (sClusterMqtt.connected()) {
                    sClusterMqtt.publish(slot->topic, reinterpret_cast<const char*>(slot->buffer), slot->retained != 0);
                }
                slot->srcNodeId = 0; // Libera lo slot
                sendTunnelAck(hdr.srcNodeId);
            }
            break;
        }

        case PKT_TUNNEL_MQTT_CMD: {
            if (plainLen < sizeof(PayloadTunnelMqttCmd)) break;
            PayloadTunnelMqttCmd fwd;
            memcpy(&fwd, plain, sizeof(fwd));
            fwd.topic[sizeof(fwd.topic) - 1] = '\0';
            fwd.payload[sizeof(fwd.payload) - 1] = '\0';

            if (strcmp(fwd.topic, "__REDISC__") == 0) {
                // Differisci la callback al ciclo top-level per non saturare lo stack da 4 KB di ESP8266!
                _needFollowerRediscover = true;
                _lastTunnelRegTxMs = 0;
            } else if (_localTunnelCmdCb) {
                _localTunnelCmdCb(fwd.topic, fwd.payload);
            }
            break;
        }

        case PKT_TIME_SYNC_REQ: {
            if (_gwState != GW_STATE_LEADER || plainLen < sizeof(PayloadTimeSync)) break;
            PayloadTimeSync req;
            memcpy(&req, plain, sizeof(req));

            PayloadTimeSync rsp;
            memset(&rsp, 0, sizeof(rsp));
            uint32_t freshEpoch = 0;
            if (req.forceFreshNtp) {
                if (performLocalOneShotNtp(freshEpoch, 7500)) {
                    setLocalReferenceEpoch(freshEpoch);
                    rsp.success = 1;
                    rsp.unixEpochUtc = freshEpoch;
                }
            } else {
                freshEpoch = getClusterUnixEpoch();
                if (freshEpoch > 1700000000UL) {
                    rsp.success = 1;
                    rsp.unixEpochUtc = freshEpoch;
                }
            }

            TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, hdr.srcNodeId);
            const uint8_t* replyKey = (rec && !rec->revoked) ? rec->nodeKey : _installKey;
            sendEncryptedPacket(PKT_TIME_SYNC_RSP, hdr.srcNodeId,
                                (rec && !rec->revoked) ? KEY_SLOT_NODE_KEY : KEY_SLOT_INSTALL,
                                replyKey, &rsp, sizeof(rsp), DEFAULT_MAX_TTL, false);
            break;
        }

        case PKT_TIME_SYNC_RSP: {
            if (plainLen < sizeof(PayloadTimeSync)) break;
            PayloadTimeSync rsp;
            memcpy(&rsp, plain, sizeof(rsp));
            _receivedTimeRspOk    = (rsp.success != 0);
            _receivedTimeRspEpoch = rsp.unixEpochUtc;
            if (_receivedTimeRspOk && rsp.unixEpochUtc > 1700000000UL) {
                setLocalReferenceEpoch(rsp.unixEpochUtc);
            }
            _pendingTimeRsp = false;
            break;
        }
    }
}

void EspHaCluster::updateAdaptiveTxPower() {
    if (!_cfg.maxTxPower) {
        ClusterRadioHal::setTxPowerDbm(13.5f);
        return;
    }
    if (!_cfg.adaptiveTxPower) {
        ClusterRadioHal::setTxPowerDbm(20.5f);
        return;
    }

    auto rssiToTxDbm = [](int8_t rssi) -> float {
        if (rssi >= -55) return 9.5f;
        if (rssi >= -65) return 12.5f;
        if (rssi >= -73) return 15.5f;
        if (rssi >= -78) return 18.0f;
        return 20.5f; // Segnale debole (< -78 dBm): SEMPRE massima potenza antenna (19.5 dBm ESP32 / 20.5 dBm ESP8266)!
    };

    uint32_t now = millis();

    switch (_gwState) {
        case GW_STATE_LEADER: {
            if (!ClusterRadioHal::isRouterConnected()) {
                // Su ESP32 o se il segnale e' debole/ignoto (< -75 dBm), usa SUBITO il 100% della potenza massima!
                // Riduce a 16.5 dBm nei primi 8s SOLO su ESP8266 quando abbiamo gia' verificato che il router e' vicino.
                bool routerKnownStrong = (_routerSignalValid && _routerRssiEma >= -75);
                float assocDbm = (!LOCAL_IS_ESP32 && routerKnownStrong && (now - _stateEnteredMs) < 8000UL)
                                     ? 16.5f
                                     : 20.5f;
                ClusterRadioHal::setTxPowerDbm(assocDbm);
                return;
            }

            float targetDbm = rssiToTxDbm(_routerRssiEma);

            // Se questo Leader fa anche da ponte attivo per nodi/Follower ESP-NOW visti negli ultimi 10 minuti,
            // garantisci un margine minimo verso i nodi del cluster
            bool hasActiveFollowers = false;
            int8_t weakestPeerRssi = 0;
            for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                if (_followerTunnels[i].nodeId != 0 && (now - _followerTunnels[i].lastSeenMs) < 600000UL) {
                    hasActiveFollowers = true;
                }
                if (_remoteDevices[i].nodeId != 0 && (now - _remoteDevices[i].lastSeenMs) < 600000UL) {
                    hasActiveFollowers = true;
                    if (weakestPeerRssi == 0 || _remoteDevices[i].lastRssi < weakestPeerRssi) {
                        weakestPeerRssi = _remoteDevices[i].lastRssi;
                    }
                }
            }
            if (hasActiveFollowers) {
                float peerFloor = LOCAL_IS_ESP32 && weakestPeerRssi < 0
                                      ? rssiToTxDbm(weakestPeerRssi)
                                      : 15.0f;
                if (peerFloor < 14.0f) peerFloor = 14.0f;
                if (targetDbm < peerFloor) targetDbm = peerFloor;
            }

            ClusterRadioHal::setTxPowerDbm(targetDbm);
            break;
        }

        case GW_STATE_FOLLOWER: {
            if (_followerLastHopCount > 0 || _peerLinkQualityPct < 55) {
                _followerTxDbm = 20.5f;
            } else if (_peerLinkQualityPct < 75 && _followerTxDbm < 17.5f) {
                _followerTxDbm = 17.5f;
            } else if (_peerLinkQualityPct < 88 && _followerTxDbm < 14.5f) {
                _followerTxDbm = 14.5f;
            } else if (_followerLastHopCount == 0 && _peerLinkQualityPct >= 92 &&
                       (now - _lastAdaptiveTxEvalMs) >= 20000UL) {
                _lastAdaptiveTxEvalMs = now;
                if (_followerTxDbm > 10.5f) {
                    _followerTxDbm -= 1.5f;
                    if (_followerTxDbm < 10.5f) _followerTxDbm = 10.5f;
                }
            }
            ClusterRadioHal::setTxPowerDbm(_followerTxDbm);
            break;
        }

        case GW_STATE_LEAF_ONLY: {
            float leafDbm = (_rtcFast.txFailStreak == 0) ? 15.5f : ((_rtcFast.txFailStreak == 1) ? 18.0f : 20.5f);
            ClusterRadioHal::setTxPowerDbm(leafDbm);
            break;
        }

        case GW_STATE_DISCOVERY:
        case GW_STATE_CANDIDATE:
        default: {
            bool needFullPower = LOCAL_IS_ESP32 || !_routerSignalValid || _routerRssiEma < -75 || _discoverySweepFails > 0;
            ClusterRadioHal::setTxPowerDbm(needFullPower ? 20.5f : 17.0f);
            break;
        }
    }
}

void EspHaCluster::enterLeaderMode() {
    if (_gwState == GW_STATE_LEADER) return;

    _gwState = GW_STATE_LEADER;
    _stateEnteredMs = millis();
    _currentLeaderId = _localNodeId;
    strncpy(_currentLeaderName, _cfg.nodeName, sizeof(_currentLeaderName) - 1);
    _leaderMqttDownSinceMs = millis();
    _failoverCount++;

    updateAdaptiveTxPower();
    bool weakOrFarWifi = (!_routerSignalValid || _routerRssiEma <= -83);
    Serial.printf("[CLUSTER] >>> ELETTO GATEWAY LEADER ('%s' [%08lX], Score %u, TX %.1f dBm%s) -> Connessione al Router Wi-Fi e Home Assistant!\n",
                  _cfg.nodeName, static_cast<unsigned long>(_localNodeId), _localScore, getCurrentTxPowerDbm(),
                  LOCAL_IS_ESP32 ? ", HT20" : "");

    // FIX: il Leader associato al router deve restare SEMPRE con la radio in ascolto (NONE_SLEEP / PS_NONE):
    // in Modem Sleep il ricevitore e' spento tra i beacon e il Leader perde probe, heartbeat dei Follower
    // e comandi ESP-NOW (e' il motivo per cui i nodi non lo trovavano).
    ClusterRadioHal::connectToRouter(_cfg.wifiSsid, _cfg.wifiPassword, _cfg.wifiHostname,
                                     _cfg.maxTxPower, false, weakOrFarWifi);
    _lastWifiAttemptMs = millis();
    _lastRouterScanMs  = millis();
    _lastMqttAttemptMs = 0;
    _lastHeartbeatTxMs = 0;
    _otherLeaderId = 0;
    _otherLeaderCleanStreak = 0;
}

void EspHaCluster::stepDownToFollower(uint32_t newLeaderId, uint16_t newScore, const char* newName, uint8_t channel) {
    bool wasLeader = (_gwState == GW_STATE_LEADER);
    _gwState            = GW_STATE_FOLLOWER;
    _stateEnteredMs     = millis();
    _currentLeaderId    = newLeaderId;
    _currentLeaderScore = newScore;
    strncpy(_currentLeaderName, newName ? newName : "Leader", sizeof(_currentLeaderName) - 1);
    _lastLeaderHbMs         = millis();
    _peerLinkQualityPct     = 85;
    _lastPeerQualityTickMs  = millis();
    _otherLeaderCleanStreak = 0;
    _leaderTunnelAckSeen    = false;

    if (channel >= 1 && channel <= 13) {
        _clusterChannel = channel;
        _rtcFast.wifiChannel = channel;
        ClusterStorage::saveRtcFastState(_rtcFast);
    }

    if (wasLeader || ClusterRadioHal::isRouterConnected()) {
        if (sClusterMqtt.connected()) {
            sClusterMqtt.disconnect();
        }
        Serial.printf("[CLUSTER] Step-down a FOLLOWER (Leader attivo: '%s' [%08lX]): disconnessione dal Router Wi-Fi (0 carico AP!).\n",
                      _currentLeaderName, static_cast<unsigned long>(newLeaderId));
        ClusterRadioHal::disconnectFromRouterKeepEspNow(_clusterChannel);
    } else {
        ClusterRadioHal::setChannel(_clusterChannel);
    }

    _needFollowerRediscover = true;
    _lastTunnelRegTxMs      = 0;
    _fastTunnelRegLeft      = 3;
    _followerTxDbm          = 16.5f;
    _lastAdaptiveTxEvalMs   = millis();
    updateLocalLeaderScore();
    updateAdaptiveTxPower();
}

void EspHaCluster::runGatewayStateMachine() {
    uint32_t now = millis();

    bool hasWifiCreds = (_cfg.wifiSsid != nullptr && _cfg.wifiSsid[0] != '\0' &&
                         _cfg.mqttHost != nullptr && _cfg.mqttHost[0] != '\0');

    // Aggiornamento periodico RSSI del Router (solo se il Gateway ha credenziali Wi-Fi configurate):
    // - Se LEADER connesso: legge WiFi.RSSI() istantaneamente ogni 5s
    // - Se FOLLOWER scollegato: fa uno scan SSID mirato di 120ms solo ogni 30 minuti!
    uint32_t scanPeriod = (_gwState == GW_STATE_LEADER) ? 5000UL : ROUTER_PASSIVE_SCAN_MS;
    if (hasWifiCreds && (now - _lastRouterScanMs) >= scanPeriod) {
        _lastRouterScanMs = now;
        int8_t newRssi = -95;
        uint8_t newCh = _clusterChannel;
        if (ClusterRadioHal::measureRouterSignal(_cfg.wifiSsid, _gwState == GW_STATE_LEADER,
                                                 newRssi, newCh, _clusterChannel)) {
            if (!_routerSignalValid) {
                _routerRssiEma    = newRssi;
                _routerRssiJitter = 0;
            } else {
                int diff = abs(static_cast<int>(newRssi) - static_cast<int>(_routerRssiEma));
                _routerRssiJitter = static_cast<uint8_t>((_routerRssiJitter * 3 + diff) / 4);
                _routerRssiEma    = static_cast<int8_t>((static_cast<int>(_routerRssiEma) * 3 + newRssi) / 4);
            }
            _routerSignalValid = true;
            if (_gwState == GW_STATE_LEADER && newCh >= 1 && newCh <= 13) {
                _clusterChannel = newCh;
            }
        } else if (_gwState == GW_STATE_LEADER && !ClusterRadioHal::isRouterConnected()) {
            _routerSignalValid = false;
        }
        updateLocalLeaderScore();
        updateAdaptiveTxPower();
    }

    if ((now - _lastAdaptiveTxEvalMs) >= 5000UL && _gwState != GW_STATE_FOLLOWER) {
        _lastAdaptiveTxEvalMs = now;
        updateAdaptiveTxPower();
    } else if (_gwState == GW_STATE_FOLLOWER) {
        updateAdaptiveTxPower();
    }

    switch (_gwState) {
        case GW_STATE_DISCOVERY: {
            uint32_t jitterWait = DISCOVERY_LISTEN_MS + (_localNodeId % 350UL);
            if ((now - _stateEnteredMs) >= jitterWait) {
                // FIX: se il router non e' raggiungibile (o il nodo non ha Wi-Fi) cerca PRIMA il canale
                // del cluster con uno sweep 1..13. Prima un nodo che non vedeva il router si eleggeva
                // subito Leader (Score 10) restando su un canale a caso senza mai sentire il vero Leader.
                bool needSweep = (!hasWifiCreds) || (!_routerSignalValid && _discoverySweepFails < 3);
                if (needSweep) {
                    bool found = discoverClusterChannelQuick();
                    _stateEnteredMs = millis();
                    if (found) {
                        _discoverySweepFails = 0;
                    } else if (hasWifiCreds) {
                        _discoverySweepFails++;
                    }
                    break;
                }
                _gwState = GW_STATE_CANDIDATE;
                _stateEnteredMs = now;

                PayloadHeartbeat claim;
                memset(&claim, 0, sizeof(claim));
                claim.leaderScore   = _localScore;
                claim.routerRssiEma = _routerRssiEma;
                claim.wifiChannel   = _clusterChannel;
                claim.mqttConnected = 0;
                strncpy(claim.leaderName, _cfg.nodeName, sizeof(claim.leaderName) - 1);
                sendEncryptedPacket(PKT_ELECTION_CLAIM, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                    &claim, sizeof(claim), DEFAULT_MAX_TTL, false);
            }
            break;
        }

        case GW_STATE_CANDIDATE: {
            // Backoff inversamente proporzionale al punteggio: chi ha segnale migliore diventa Leader per primo!
            uint32_t scoreDelay = (1000U - constrain(_localScore, 0, 1000)) / 4U;
            if ((now - _stateEnteredMs) >= (ELECTION_WINDOW_MS + scoreDelay)) {
                enterLeaderMode();
            }
            break;
        }

        case GW_STATE_FOLLOWER: {
            // 1. Controlla timeout Heartbeat del Leader -> FAILOVER AUTOMATICO!
            bool leaderTimedOut = ((now - _lastLeaderHbMs) > LEADER_TIMEOUT_MS);
            if (leaderTimedOut) {
                if (!hasWifiCreds) {
                    // Gateway senza Wi-Fi: torna in ricerca canale ESP-NOW aspettando il nuovo Leader!
                    Serial.println("[CLUSTER] Leader perso (Gateway senza Wi-Fi): ricerca nuovo canale/Leader ESP-NOW...");
                    _gwState = GW_STATE_DISCOVERY;
                    _stateEnteredMs = now;
                    discoverClusterChannelQuick();
                    break;
                }
                Serial.println("[CLUSTER] Timeout Heartbeat Leader! Avvio elezione Failover per sostituirlo...");
                _gwState = GW_STATE_CANDIDATE;
                _stateEnteredMs = now;

                PayloadHeartbeat claim;
                memset(&claim, 0, sizeof(claim));
                claim.leaderScore   = _localScore;
                claim.routerRssiEma = _routerRssiEma;
                claim.wifiChannel   = _clusterChannel;
                strncpy(claim.leaderName, _cfg.nodeName, sizeof(claim.leaderName) - 1);
                sendEncryptedPacket(PKT_ELECTION_CLAIM, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                    &claim, sizeof(claim), DEFAULT_MAX_TTL, false);
                break;
            }

            // 1B. Decadimento continuo qualita' link ESP-NOW verso il Peer Leader & promozione a Wi-Fi Diretto!
            if ((now - _lastPeerQualityTickMs) >= 1500UL) {
                _lastPeerQualityTickMs = now;
                if ((now - _lastLeaderHbMs) >= 1600UL) {
                    _peerLinkQualityPct = static_cast<uint8_t>((static_cast<uint16_t>(_peerLinkQualityPct) * 3U) / 4U);
                }
            }

            bool localWifiIsGood = (hasWifiCreds && _routerSignalValid && _routerRssiEma >= -80);
            if (localWifiIsGood && (now - _stateEnteredMs) >= 12000UL && _peerLinkQualityPct < 50) {
                Serial.printf("[CLUSTER] Peer Leader '%s' lontano/instabile (Qualita' ESP-NOW %u%%) ma Wi-Fi vicino (%d dBm) -> Passo a Wi-Fi Diretto (Zone Leader)!\n",
                              _currentLeaderName, _peerLinkQualityPct, _routerRssiEma);
                _zoneLeaderHoldUntilMs = now + 600000UL; // Mantieni Wi-Fi diretto stabile per almeno 10 minuti
                enterLeaderMode();
                break;
            }

            // 2. Se il Peer e' vicino ma il nostro segnale Wi-Fi e' NETTAMENTE superiore (+65 punti), candidiamoci!
            if (_routerSignalValid && _localScore > (_currentLeaderScore + 65) && (now - _stateEnteredMs) > 30000UL) {
                Serial.printf("[CLUSTER] Segnale locale molto piu' stabile del Leader (%u vs %u) -> Avvio subentro!\n",
                              _localScore, _currentLeaderScore);
                _gwState = GW_STATE_CANDIDATE;
                _stateEnteredMs = now;

                PayloadHeartbeat claim;
                memset(&claim, 0, sizeof(claim));
                claim.leaderScore   = _localScore;
                claim.routerRssiEma = _routerRssiEma;
                claim.wifiChannel   = _clusterChannel;
                strncpy(claim.leaderName, _cfg.nodeName, sizeof(claim.leaderName) - 1);
                sendEncryptedPacket(PKT_ELECTION_CLAIM, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                    &claim, sizeof(claim), DEFAULT_MAX_TTL, false);
                break;
            }

            // 3. Rinnova registrazione Tunnel MQTT presso il Leader attivo (NODE_ID_LEADER: attraversa automaticamente
            //    qualsiasi ripetitore Multi-Hop come Presa e arriva sempre a chi e' davvero LEADER in quel momento!).
            //    All'avvio o dopo un cambio Leader invia 3 registrazioni rapide ogni 2.5s per zero perdite su segnale debole.
            uint32_t regIntervalMs = (_fastTunnelRegLeft > 0) ? 2500UL : 25000UL;
            if (_hasLocalCustomTunnel && _currentLeaderMqttUp &&
                (_lastTunnelRegTxMs == 0 || (now - _lastTunnelRegTxMs) >= regIntervalMs)) {
                _lastTunnelRegTxMs = now;
                if (_fastTunnelRegLeft > 0) _fastTunnelRegLeft--;
                PayloadTunnelSubReg reg;
                memset(&reg, 0, sizeof(reg));
                strncpy(reg.nodeName, _cfg.nodeName, sizeof(reg.nodeName) - 1);
                strncpy(reg.cmdTopicFilter, _localCmdFilter, sizeof(reg.cmdTopicFilter) - 1);
                strncpy(reg.availTopic, _localAvailTopic, sizeof(reg.availTopic) - 1);
                sendEncryptedPacket(PKT_TUNNEL_SUB_REG, NODE_ID_LEADER, KEY_SLOT_NODE_KEY, nullptr,
                                    &reg, sizeof(reg), DEFAULT_MAX_TTL, false);

                if (_needFollowerRediscover) {
                    _needFollowerRediscover = false;
                    if (_localRediscoverCb) _localRediscoverCb();
                }
            }
            break;
        }

        case GW_STATE_LEADER: {
            runLeaderMqttLoop();

            // Emetti Heartbeat 1Hz a tutto il cluster
            if ((now - _lastHeartbeatTxMs) >= HEARTBEAT_INTERVAL_MS) {
                _lastHeartbeatTxMs = now;
                updateLocalLeaderScore();

                uint8_t pairRemSec = 0;
                if (_pairingWindowEndMs != 0) {
                    int32_t remMs = static_cast<int32_t>(_pairingWindowEndMs - now);
                    if (remMs > 0) {
                        pairRemSec = static_cast<uint8_t>((remMs + 999) / 1000);
                    } else {
                        _pairingWindowEndMs = 0;
                        _lastClusterDiagPubMs = 0; // Aggiorna HA che il pairing si e' chiuso
                    }
                }

                PayloadHeartbeat hb;
                memset(&hb, 0, sizeof(hb));
                hb.leaderScore    = _localScore;
                hb.routerRssiEma  = _routerRssiEma;
                hb.wifiChannel    = ClusterRadioHal::getCurrentChannel();
                _clusterChannel   = hb.wifiChannel;
                hb.mqttConnected  = sClusterMqtt.connected() ? 1 : 0;
                hb.pairingOpenSec = pairRemSec;
                hb.unixEpochUtc   = getClusterUnixEpoch();
                strncpy(hb.leaderName, _cfg.nodeName, sizeof(hb.leaderName) - 1);

                sendEncryptedPacket(PKT_LEADER_HEARTBEAT, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                    &hb, sizeof(hb), DEFAULT_MAX_TTL, false);
            }

            // Se il Leader non riesce a restare connesso al Router + MQTT per oltre 22 secondi:
            // FERMA subito WiFi.begin() (che altrimenti fa saltare la radio sui 13 canali rendendola sorda a ESP-NOW!)
            // e torna in DISCOVERY per cercare un altro Gateway Leader attivo nella rete!
            if (!sClusterMqtt.connected() && _leaderMqttDownSinceMs != 0 &&
                (now - _leaderMqttDownSinceMs) > (LEADER_MQTT_FAIL_MAX_MS + 10000UL)) {
                Serial.println("[CLUSTER] Wi-Fi/MQTT instabile o assente per >22s: rilascio ruolo LEADER e cerco altri Gateway via ESP-NOW...");
                if (sClusterMqtt.connected()) {
                    sClusterMqtt.disconnect();
                }
                ClusterRadioHal::disconnectFromRouterKeepEspNow(_clusterChannel);
                _routerSignalValid   = false;
                _discoverySweepFails = 0;
                _gwState             = GW_STATE_DISCOVERY;
                _stateEnteredMs      = millis();
                updateLocalLeaderScore();
                discoverClusterChannelQuick();
                if (_gwState == GW_STATE_DISCOVERY) {
                    _stateEnteredMs = millis();
                }
            }
            break;
        }

        default:
            break;
    }
}

void EspHaCluster::runLeaderMqttLoop() {
    uint32_t now = millis();
    bool wifiOk = ClusterRadioHal::isRouterConnected();

    if (!wifiOk) {
        if (_leaderMqttDownSinceMs == 0) _leaderMqttDownSinceMs = now;
        if ((now - _lastWifiAttemptMs) >= 20000UL) {
            _lastWifiAttemptMs = now;
            updateAdaptiveTxPower();
            bool weakOrFarWifi = (!_routerSignalValid || _routerRssiEma <= -80);
            Serial.printf("[CLUSTER-WIFI] Tentativo riconnessione a '%s' (stato WiFi=%d, TX=%.1f dBm)...\n",
                          _cfg.wifiSsid, static_cast<int>(WiFi.status()), getCurrentTxPowerDbm());
            ClusterRadioHal::connectToRouter(_cfg.wifiSsid, _cfg.wifiPassword, _cfg.wifiHostname,
                                             _cfg.maxTxPower, false, weakOrFarWifi);
        }
        return;
    }

    _clusterChannel = ClusterRadioHal::getCurrentChannel();

    if (!sClusterMqtt.connected()) {
        if (_leaderMqttDownSinceMs == 0) _leaderMqttDownSinceMs = now;
        if (_lastMqttAttemptMs == 0 || (now - _lastMqttAttemptMs) >= 5000UL) {
            _lastMqttAttemptMs = now;

            char clientId[40];
            snprintf(clientId, sizeof(clientId), "ehc_leader_%08lX", static_cast<unsigned long>(_localNodeId));
            char availTopic[64];
            snprintf(availTopic, sizeof(availTopic), "%s/supervisor/availability", _cfg.clusterTopicPrefix);

            bool ok;
            if (_cfg.mqttUser && _cfg.mqttUser[0] != '\0') {
                ok = sClusterMqtt.connect(clientId, _cfg.mqttUser, _cfg.mqttPassword, availTopic, 1, true, "offline");
            } else {
                ok = sClusterMqtt.connect(clientId, availTopic, 1, true, "offline");
            }

            if (ok) {
                _leaderMqttDownSinceMs = 0;
                if (WiFi.status() == WL_CONNECTED) {
                    _routerRssiEma = static_cast<int8_t>(WiFi.RSSI());
                    _routerSignalValid = true;
                }
                updateLocalLeaderScore();
                updateAdaptiveTxPower();
                Serial.printf("[CLUSTER-MQTT] Leader connesso a Home Assistant MQTT (IP %s, Canale %u, RSSI %d dBm, TX %.1f dBm)!\n",
                              WiFi.localIP().toString().c_str(), _clusterChannel, _routerRssiEma, getCurrentTxPowerDbm());

                sClusterMqtt.publish(availTopic, "online", true);

                char haBirthTopic[48];
                snprintf(haBirthTopic, sizeof(haBirthTopic), "%s/status", _cfg.haDiscoveryPrefix);
                sClusterMqtt.subscribe(haBirthTopic);

                char supCmdWild[64];
                snprintf(supCmdWild, sizeof(supCmdWild), "%s/supervisor/cmd/+", _cfg.clusterTopicPrefix);
                sClusterMqtt.subscribe(supCmdWild);

                char nodeCmdWild[64];
                snprintf(nodeCmdWild, sizeof(nodeCmdWild), "%s/node/+/cmd/+", _cfg.clusterTopicPrefix);
                sClusterMqtt.subscribe(nodeCmdWild);

                // Sottoscrivi il tunnel locale (es. PortaGalline quando e' essa stessa Leader!)
                if (_hasLocalCustomTunnel && _localCmdFilter[0] != '\0') {
                    sClusterMqtt.subscribe(_localCmdFilter);
                    if (_localAvailTopic[0] != '\0') {
                        sClusterMqtt.publish(_localAvailTopic, "online", true);
                    }
                }

                // Ri-sottoscrivi eventuali Gateway Follower gia' registrati e chiedi loro di ripubblicare Discovery (es. dopo riavvio Mosquitto!)
                for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                    if (_followerTunnels[i].nodeId != 0 && _followerTunnels[i].cmdFilter[0] != '\0') {
                        sClusterMqtt.subscribe(_followerTunnels[i].cmdFilter);
                        if (_followerTunnels[i].availTopic[0] != '\0') {
                            sClusterMqtt.publish(_followerTunnels[i].availTopic, "online", true);
                        }
                        PayloadTunnelMqttCmd re;
                        memset(&re, 0, sizeof(re));
                        strncpy(re.topic, "__REDISC__", sizeof(re.topic) - 1);
                        TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, _followerTunnels[i].nodeId);
                        sendEncryptedPacket(PKT_TUNNEL_MQTT_CMD, _followerTunnels[i].nodeId,
                                            KEY_SLOT_NODE_KEY, rec ? rec->nodeKey : nullptr,
                                            &re, sizeof(re), DEFAULT_MAX_TTL, false);
                    }
                }

                publishClusterSupervisorDiscovery();
                publishClusterSupervisorState();

                // Notifica l'applicazione locale (es. PortaGalline) di pubblicare il proprio Discovery + Stato
                if (_localRediscoverCb) {
                    _localRediscoverCb();
                }

                // Pubblica anche le entita' compatte locali (se presenti) e quelle dei nodi remoti in cache
                if (_localEntityCount > 0) {
                    pushCompactTelemetry(true, false, 0);
                }
                for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
                    if (_remoteDevices[i].nodeId != 0 && _remoteDevices[i].entityCount > 0) {
                        publishRemoteDeviceDiscovery(_remoteDevices[i]);
                        publishRemoteDeviceState(_remoteDevices[i]);
                    }
                }
            } else {
                Serial.printf("[CLUSTER-MQTT] Connessione fallita a %s:%u (rc=%d), riprovo tra 5s.\n",
                              _cfg.mqttHost, _cfg.mqttPort, sClusterMqtt.state());
            }
        }
        return;
    }

    sClusterMqtt.loop();

    if (_pendingLeaderRediscover && sClusterMqtt.connected()) {
        _pendingLeaderRediscover = false;
        publishClusterSupervisorDiscovery();
        publishClusterSupervisorState();
        if (_localRediscoverCb) _localRediscoverCb();
        for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
            if (_followerTunnels[i].nodeId != 0) {
                PayloadTunnelMqttCmd re;
                memset(&re, 0, sizeof(re));
                strncpy(re.topic, "__REDISC__", sizeof(re.topic) - 1);
                TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, _followerTunnels[i].nodeId);
                sendEncryptedPacket(PKT_TUNNEL_MQTT_CMD, _followerTunnels[i].nodeId,
                                    KEY_SLOT_NODE_KEY, rec ? rec->nodeKey : nullptr,
                                    &re, sizeof(re), DEFAULT_MAX_TTL, false);
            }
            if (_remoteDevices[i].nodeId != 0 && _remoteDevices[i].entityCount > 0) {
                publishRemoteDeviceDiscovery(_remoteDevices[i]);
                publishRemoteDeviceState(_remoteDevices[i]);
            }
        }
    }

    if (_lastClusterDiagPubMs == 0 || (now - _lastClusterDiagPubMs) >= 15000UL || _pairingWindowEndMs != 0) {
        if (_lastClusterDiagPubMs == 0 || (now - _lastClusterDiagPubMs) >= (_pairingWindowEndMs != 0 ? 2000UL : 15000UL)) {
            publishClusterSupervisorState();
        }
    }
}

void EspHaCluster::publishClusterSupervisorDiscovery() {
    if (!sClusterMqtt.connected()) return;

    auto pubSup = [&](const char* comp, const char* objId) {
        snprintf_P(sMqttFmtTopic, sizeof(sMqttFmtTopic), PSTR("%s/%s/ehc_supervisor/%s/config"), _cfg.haDiscoveryPrefix, comp, objId);
        snprintf_P(sMqttFmtPayload, sizeof(sMqttFmtPayload),
                   PSTR("{"
                        "\"uniq_id\":\"ehc_sup_%s\","
                        "\"avty_t\":\"%s/supervisor/availability\","
                        "%s,"
                        "\"dev\":{"
                          "\"ids\":[\"ehc_cluster_supervisor\"],"
                          "\"name\":\"Cluster Gateway ESP-NOW\","
                          "\"mdl\":\"Multi-Gateway Auto-Failover\","
                          "\"mf\":\"EspHaCluster\","
                          "\"sw\":\"1.1.0\""
                        "}"
                        "}"),
                   objId, _cfg.clusterTopicPrefix, sMqttFmtExtra);
        sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);
    };

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Gateway Leader Attivo\",\"ic\":\"mdi:crown\","
                    "\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.leader }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "leader_attivo");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Score Stabilita Leader\",\"ic\":\"mdi:signal-distance-variant\","
                    "\"ent_cat\":\"diagnostic\",\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.score }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "leader_score");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Nodi Accoppiati Attivi\",\"ic\":\"mdi:access-point-network\","
                    "\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.nodes }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "nodi_attivi");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Contatore Failover\",\"ic\":\"mdi:swap-horizontal-bold\","
                    "\"ent_cat\":\"diagnostic\",\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.failovers }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "failover_count");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Stato Pairing Sicuro\",\"ic\":\"mdi:shield-key-outline\","
                    "\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.pairing }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "stato_pairing");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Ultimo Evento Sicurezza\",\"ic\":\"mdi:shield-alert-outline\","
                    "\"ent_cat\":\"diagnostic\",\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.last_ev }}\""),
               _cfg.clusterTopicPrefix);
    pubSup("sensor", "ultimo_evento");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Abilita Pairing Nuovi Nodi (60s)\",\"ic\":\"mdi:link-plus\","
                    "\"ent_cat\":\"config\",\"cmd_t\":\"%s/supervisor/cmd/pair\",\"pl_prs\":\"PRESS\""),
               _cfg.clusterTopicPrefix);
    pubSup("button", "apri_pairing");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Forza Rielezione Leader\",\"ic\":\"mdi:sync-alert\","
                    "\"ent_cat\":\"config\",\"cmd_t\":\"%s/supervisor/cmd/reelect\",\"pl_prs\":\"PRESS\""),
               _cfg.clusterTopicPrefix);
    pubSup("button", "forza_rielezione");

    snprintf_P(sMqttFmtExtra, sizeof(sMqttFmtExtra),
               PSTR("\"name\":\"Revoca Nodo (ID Hex 8 cifre)\",\"ic\":\"mdi:account-cancel-outline\","
                    "\"ent_cat\":\"config\",\"min\":8,\"max\":10,"
                    "\"stat_t\":\"%s/supervisor/state\",\"val_tpl\":\"{{ value_json.revoked }}\","
                    "\"cmd_t\":\"%s/supervisor/cmd/revoke\""),
               _cfg.clusterTopicPrefix, _cfg.clusterTopicPrefix);
    pubSup("text", "revoca_nodo");
}

void EspHaCluster::publishClusterSupervisorState() {
    if (!sClusterMqtt.connected()) return;
    _lastClusterDiagPubMs = millis();

    uint8_t trustedCount = 0;
    for (size_t i = 0; i < MAX_TRUSTED_NODES; ++i) {
        if (_whitelist[i].nodeId != 0 && !_whitelist[i].revoked) {
            trustedCount++;
        }
    }

    char pairStr[40];
    if (_pairingWindowEndMs != 0 && static_cast<int32_t>(_pairingWindowEndMs - millis()) > 0) {
        int sec = (static_cast<int>(_pairingWindowEndMs - millis()) + 999) / 1000;
        snprintf(pairStr, sizeof(pairStr), "APERTO (%ds rimasti)", sec);
    } else {
        _pairingWindowEndMs = 0;
        snprintf(pairStr, sizeof(pairStr), "Chiuso (Whitelist protetta)");
    }

    snprintf(sMqttFmtTopic, sizeof(sMqttFmtTopic), "%s/supervisor/state", _cfg.clusterTopicPrefix);
    snprintf(sMqttFmtPayload, sizeof(sMqttFmtPayload),
             "{"
             "\"leader\":\"%s [%08lX] (CH %u)\","
             "\"score\":%u,"
             "\"nodes\":%u,"
             "\"failovers\":%u,"
             "\"pairing\":\"%s\","
             "\"last_ev\":\"%s\","
             "\"revoked\":\"\""
             "}",
             _cfg.nodeName, static_cast<unsigned long>(_localNodeId), _clusterChannel,
             _localScore, trustedCount, _failoverCount, pairStr, _lastPairingEvent);

    sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);
}

void EspHaCluster::publishRemoteDeviceDiscovery(RemoteDeviceState& dev) {
    if (!sClusterMqtt.connected() || dev.nodeId == 0) return;

    char nodeHex[12];
    snprintf(nodeHex, sizeof(nodeHex), "%08lX", static_cast<unsigned long>(dev.nodeId));
    const char* devName = (dev.nodeName[0] != '\0') ? dev.nodeName : nodeHex;

    for (uint8_t i = 0; i < dev.entityCount && i < 8; ++i) {
        const CompactEntityDef& e = dev.entities[i];
        if (e.key[0] == '\0') continue;

        const char* comp = "sensor";
        if (e.entityType == ENT_SENSOR_FLOAT) {
            comp = "sensor";
            snprintf(sMqttFmtExtra, sizeof(sMqttFmtExtra),
                     "\"name\":\"%s\",%s%s%s%s%s%s\"stat_cla\":\"measurement\","
                     "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json.%s }}\"",
                     e.name,
                     e.devClass[0] ? "\"dev_cla\":\"" : "", e.devClass, e.devClass[0] ? "\"," : "",
                     e.unit[0] ? "\"unit_of_meas\":\"" : "", e.unit, e.unit[0] ? "\"," : "",
                     _cfg.clusterTopicPrefix, nodeHex, e.key);
        } else if (e.entityType == ENT_BINARY_SENSOR) {
            comp = "binary_sensor";
            snprintf(sMqttFmtExtra, sizeof(sMqttFmtExtra),
                     "\"name\":\"%s\",%s%s%s\"pl_on\":\"ON\",\"pl_off\":\"OFF\","
                     "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json.%s }}\"",
                     e.name,
                     e.devClass[0] ? "\"dev_cla\":\"" : "", e.devClass, e.devClass[0] ? "\"," : "",
                     _cfg.clusterTopicPrefix, nodeHex, e.key);
        } else if (e.entityType == ENT_SWITCH) {
            comp = "switch";
            snprintf(sMqttFmtExtra, sizeof(sMqttFmtExtra),
                     "\"name\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\","
                     "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json.%s }}\","
                     "\"cmd_t\":\"%s/node/%s/cmd/%u\"",
                     e.name, _cfg.clusterTopicPrefix, nodeHex, e.key,
                     _cfg.clusterTopicPrefix, nodeHex, e.entityIndex);
        } else if (e.entityType == ENT_NUMBER) {
            comp = "number";
            snprintf(sMqttFmtExtra, sizeof(sMqttFmtExtra),
                     "\"name\":\"%s\",\"min\":%d,\"max\":%d,\"step\":1,\"mode\":\"box\",%s%s%s"
                     "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json.%s }}\","
                     "\"cmd_t\":\"%s/node/%s/cmd/%u\"",
                     e.name, e.minVal, e.maxVal,
                     e.unit[0] ? "\"unit_of_meas\":\"" : "", e.unit, e.unit[0] ? "\"," : "",
                     _cfg.clusterTopicPrefix, nodeHex, e.key,
                     _cfg.clusterTopicPrefix, nodeHex, e.entityIndex);
        } else if (e.entityType == ENT_BUTTON) {
            comp = "button";
            snprintf(sMqttFmtExtra, sizeof(sMqttFmtExtra),
                     "\"name\":\"%s\",\"pl_prs\":\"PRESS\","
                     "\"cmd_t\":\"%s/node/%s/cmd/%u\"",
                     e.name, _cfg.clusterTopicPrefix, nodeHex, e.entityIndex);
        }

        snprintf_P(sMqttFmtTopic, sizeof(sMqttFmtTopic), PSTR("%s/%s/ehc_%s/%s/config"),
                   _cfg.haDiscoveryPrefix, comp, nodeHex, e.key);
        snprintf_P(sMqttFmtPayload, sizeof(sMqttFmtPayload),
                   PSTR("{\"uniq_id\":\"ehc_%s_%s\",%s,"
                        "\"dev\":{\"ids\":[\"ehc_%s\"],\"name\":\"%s\",\"mdl\":\"ESP-NOW Node\",\"mf\":\"EspHaCluster\",\"via_device\":\"ehc_cluster_supervisor\"}}"),
                   nodeHex, e.key, sMqttFmtExtra, nodeHex, devName);
        sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);
    }

    // Sensore RSSI ESP-NOW sempre presente per ogni nodo remoto
    snprintf_P(sMqttFmtTopic, sizeof(sMqttFmtTopic), PSTR("%s/sensor/ehc_%s/rssi/config"), _cfg.haDiscoveryPrefix, nodeHex);
    snprintf_P(sMqttFmtPayload, sizeof(sMqttFmtPayload),
               PSTR("{\"uniq_id\":\"ehc_%s_rssi\",\"name\":\"Segnale ESP-NOW\",\"dev_cla\":\"signal_strength\","
                    "\"unit_of_meas\":\"dBm\",\"ent_cat\":\"diagnostic\","
                    "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json._rssi }}\","
                    "\"dev\":{\"ids\":[\"ehc_%s\"],\"name\":\"%s\",\"mdl\":\"ESP-NOW Node\",\"mf\":\"EspHaCluster\"}}"),
               nodeHex, _cfg.clusterTopicPrefix, nodeHex, nodeHex, devName);
    sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);

    // Se il nodo e' a batteria, pubblica automaticamente anche il sensore Batteria (%)!
    if (dev.batteryPct <= 100) {
        snprintf_P(sMqttFmtTopic, sizeof(sMqttFmtTopic), PSTR("%s/sensor/ehc_%s/battery/config"), _cfg.haDiscoveryPrefix, nodeHex);
        snprintf_P(sMqttFmtPayload, sizeof(sMqttFmtPayload),
                   PSTR("{\"uniq_id\":\"ehc_%s_bat\",\"name\":\"Batteria\",\"dev_cla\":\"battery\","
                        "\"unit_of_meas\":\"%%\",\"ent_cat\":\"diagnostic\","
                        "\"stat_t\":\"%s/node/%s/state\",\"val_tpl\":\"{{ value_json._bat }}\","
                        "\"dev\":{\"ids\":[\"ehc_%s\"],\"name\":\"%s\",\"mdl\":\"ESP-NOW Battery Leaf\",\"mf\":\"EspHaCluster\"}}"),
                   nodeHex, _cfg.clusterTopicPrefix, nodeHex, nodeHex, devName);
        sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);
    }

    dev.discoveryPublished = true;
}

void EspHaCluster::publishRemoteDeviceState(const RemoteDeviceState& dev) {
    if (!sClusterMqtt.connected() || dev.nodeId == 0) return;

    char nodeHex[12];
    snprintf(nodeHex, sizeof(nodeHex), "%08lX", static_cast<unsigned long>(dev.nodeId));

    size_t pos = static_cast<size_t>(snprintf(sMqttFmtPayload, sizeof(sMqttFmtPayload), "{\"_rssi\":%d", static_cast<int>(dev.lastRssi)));
    if (dev.batteryPct <= 100 && pos < sizeof(sMqttFmtPayload) - 32) {
        pos += static_cast<size_t>(snprintf(sMqttFmtPayload + pos, sizeof(sMqttFmtPayload) - pos, ",\"_bat\":%u,\"_mv\":%u",
                                            dev.batteryPct, dev.batteryMv));
    }

    for (uint8_t i = 0; i < dev.entityCount && i < 8; ++i) {
        const CompactEntityDef& e = dev.entities[i];
        if (e.key[0] == '\0' || pos >= sizeof(sMqttFmtPayload) - 40) continue;

        if (e.entityType == ENT_SENSOR_FLOAT) {
            float fv = static_cast<float>(dev.values[i]) / 100.0f;
            pos += static_cast<size_t>(snprintf(sMqttFmtPayload + pos, sizeof(sMqttFmtPayload) - pos, ",\"%s\":%.2f", e.key, fv));
        } else if (e.entityType == ENT_BINARY_SENSOR || e.entityType == ENT_SWITCH) {
            pos += static_cast<size_t>(snprintf(sMqttFmtPayload + pos, sizeof(sMqttFmtPayload) - pos, ",\"%s\":\"%s\"",
                                                e.key, (dev.values[i] != 0) ? "ON" : "OFF"));
        } else if (e.entityType == ENT_NUMBER) {
            pos += static_cast<size_t>(snprintf(sMqttFmtPayload + pos, sizeof(sMqttFmtPayload) - pos, ",\"%s\":%ld",
                                                e.key, static_cast<long>(dev.values[i])));
        }
    }
    snprintf(sMqttFmtPayload + pos, sizeof(sMqttFmtPayload) - pos, "}");

    snprintf(sMqttFmtTopic, sizeof(sMqttFmtTopic), "%s/node/%s/state", _cfg.clusterTopicPrefix, nodeHex);
    sClusterMqtt.publish(sMqttFmtTopic, sMqttFmtPayload, true);
}

void EspHaCluster::_handleRawMqttCallback(char* topic, uint8_t* payload, unsigned int length) {
    char msg[64];
    unsigned int copyLen = (length < sizeof(msg) - 1) ? length : (sizeof(msg) - 1);
    memcpy(msg, payload, copyLen);
    msg[copyLen] = '\0';

    // 1. Birth message di Home Assistant ("homeassistant/status" == "online")
    char haBirth[48];
    snprintf(haBirth, sizeof(haBirth), "%s/status", _cfg.haDiscoveryPrefix);
    if (strcmp(topic, haBirth) == 0) {
        if (strcmp(msg, "online") == 0) {
            // Differisci al loop top-level per evitare overflow dello stack da 4 KB su ESP8266 dentro PubSubClient!
            _pendingLeaderRediscover = true;
        }
        return;
    }

    // 2. Comandi Supervisor del Cluster ("esphacluster/supervisor/cmd/...")
    char supPrefix[48];
    snprintf(supPrefix, sizeof(supPrefix), "%s/supervisor/cmd/", _cfg.clusterTopicPrefix);
    if (strncmp(topic, supPrefix, strlen(supPrefix)) == 0) {
        const char* cmd = topic + strlen(supPrefix);
        if (strcmp(cmd, "pair") == 0) {
            _pairingWindowEndMs = millis() + PAIRING_DURATION_MS;
            snprintf(_lastPairingEvent, sizeof(_lastPairingEvent), "Finestra Pairing aperta per 60s");
            Serial.println("[CLUSTER] Finestra PAIRING aperta per 60 secondi da Home Assistant!");
            publishClusterSupervisorState();
        } else if (strcmp(cmd, "reelect") == 0) {
            Serial.println("[CLUSTER] Rielezione forzata da Home Assistant -> Step-down a CANDIDATE!");
            if (sClusterMqtt.connected()) sClusterMqtt.disconnect();
            ClusterRadioHal::disconnectFromRouterKeepEspNow(_clusterChannel);
            _gwState = GW_STATE_DISCOVERY;
            _stateEnteredMs = millis();
        } else if (strcmp(cmd, "revoke") == 0) {
            uint32_t revId = static_cast<uint32_t>(strtoul(msg, nullptr, 16));
            if (revId != 0 && revId != _localNodeId) {
                ClusterStorage::revokeNode(_whitelist, revId);
                PayloadWhitelistSync syncPkt;
                memset(&syncPkt, 0, sizeof(syncPkt));
                syncPkt.action       = 2; // REVOKE
                syncPkt.targetNodeId = revId;
                sendEncryptedPacket(PKT_WHITELIST_SYNC, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr,
                                    &syncPkt, sizeof(syncPkt), DEFAULT_MAX_TTL, false);
                snprintf(_lastPairingEvent, sizeof(_lastPairingEvent),
                         "REVOCATO nodo %08lX!", static_cast<unsigned long>(revId));
                Serial.printf("[CLUSTER] REVOCATO e BANNATO nodo %08lX da tutti i Gateway!\n",
                              static_cast<unsigned long>(revId));
                publishClusterSupervisorState();
            }
        }
        return;
    }

    // 3. Comandi verso Nodi Compatti / Sensori a Batteria ("esphacluster/node/<HEX>/cmd/<IDX>")
    char nodePrefix[48];
    snprintf(nodePrefix, sizeof(nodePrefix), "%s/node/", _cfg.clusterTopicPrefix);
    if (strncmp(topic, nodePrefix, strlen(nodePrefix)) == 0) {
        const char* p = topic + strlen(nodePrefix);
        char hexBuf[9] = {0};
        strncpy(hexBuf, p, 8);
        uint32_t targetId = static_cast<uint32_t>(strtoul(hexBuf, nullptr, 16));
        const char* cmdPart = strstr(p, "/cmd/");
        if (targetId != 0 && cmdPart) {
            uint8_t entIdx = static_cast<uint8_t>(atoi(cmdPart + 5));
            int32_t val = 0;
            if (strcmp(msg, "ON") == 0 || strcmp(msg, "PRESS") == 0) val = 1;
            else if (strcmp(msg, "OFF") == 0) val = 0;
            else val = atol(msg);

            if (targetId == _localNodeId) {
                if (entIdx < _localEntityCount && _localEntities[entIdx].callback) {
                    _localEntities[entIdx].currentValue = val;
                    _localEntities[entIdx].callback(entIdx, _localEntities[entIdx].def.key, val);
                }
            } else {
                // Invia subito via ESP-NOW (se e' un Gateway sveglio) E metti anche in Mailbox (se e' un nodo a batteria in Deep Sleep!)
                PayloadEntityCommand ecmd = {1, entIdx, val, getClusterUnixEpoch()};
                TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, targetId);
                sendEncryptedPacket(PKT_ENTITY_CMD, targetId,
                                    (rec && !rec->revoked) ? KEY_SLOT_NODE_KEY : KEY_SLOT_INSTALL,
                                    (rec && !rec->revoked) ? rec->nodeKey : _installKey,
                                    &ecmd, sizeof(ecmd), DEFAULT_MAX_TTL, false);

                // Salva/aggiorna nella Mailbox per la consegna garantita al prossimo wakeup dal Deep Sleep
                int slotIdx = -1;
                for (size_t m = 0; m < MAX_MAILBOX_ITEMS; ++m) {
                    if (_mailbox[m].active && _mailbox[m].dstNodeId == targetId && _mailbox[m].entityIndex == entIdx) {
                        slotIdx = static_cast<int>(m);
                        break;
                    }
                    if (!_mailbox[m].active && slotIdx < 0) slotIdx = static_cast<int>(m);
                }
                if (slotIdx >= 0) {
                    _mailbox[slotIdx].active      = true;
                    _mailbox[slotIdx].dstNodeId   = targetId;
                    _mailbox[slotIdx].entityIndex = entIdx;
                    _mailbox[slotIdx].scaledValue = val;
                }
            }
        }
        return;
    }

    // 4. Comandi per il Tunnel locale (es. PortaGalline quando e' essa stessa Leader!)
    if (_hasLocalCustomTunnel && mqttTopicMatchesFilter(_localCmdFilter, topic)) {
        if (_localTunnelCmdCb) {
            _localTunnelCmdCb(topic, msg);
        }
        return;
    }

    // 5. Comandi destinati a un Gateway Follower (es. PortaGalline quando un altro Gateway e' Leader!)
    for (size_t i = 0; i < MAX_REMOTE_DEVICES; ++i) {
        if (_followerTunnels[i].nodeId != 0 &&
            mqttTopicMatchesFilter(_followerTunnels[i].cmdFilter, topic)) {
            PayloadTunnelMqttCmd fwd;
            memset(&fwd, 0, sizeof(fwd));
            strncpy(fwd.topic, topic, sizeof(fwd.topic) - 1);
            strncpy(fwd.payload, msg, sizeof(fwd.payload) - 1);

            TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, _followerTunnels[i].nodeId);
            sendEncryptedPacket(PKT_TUNNEL_MQTT_CMD, _followerTunnels[i].nodeId,
                                KEY_SLOT_NODE_KEY, rec ? rec->nodeKey : nullptr,
                                &fwd, sizeof(fwd), DEFAULT_MAX_TTL, false);
            return;
        }
    }
}

void EspHaCluster::loop() {
    processIncomingFrames();
    if (_cfg.role == CLUSTER_ROLE_GATEWAY) {
        runGatewayStateMachine();
    }
}

// ============================================================================
// IMPLEMENTAZIONE API 1: ENTITA' COMPATTE & DEEP SLEEP NODI A BATTERIA
// ============================================================================
static uint8_t allocEntityCommon(CompactEntityType type, const char* key, const char* name,
                                 const char* devClass, const char* unit,
                                 int16_t minV, int16_t maxV, EntityCommandCallback cb,
                                 void* slotsRaw, uint8_t& countOut, size_t maxCount) {
    struct SlotAlias {
        bool used;
        CompactEntityDef def;
        int32_t currentValue;
        EntityCommandCallback callback;
    };
    SlotAlias* slots = reinterpret_cast<SlotAlias*>(slotsRaw);
    if (countOut >= maxCount) return 255;

    uint8_t idx = countOut++;
    slots[idx].used = true;
    memset(&slots[idx].def, 0, sizeof(CompactEntityDef));
    slots[idx].def.entityIndex = idx;
    slots[idx].def.entityType  = static_cast<uint8_t>(type);
    strncpy(slots[idx].def.key, key ? key : "ent", sizeof(slots[idx].def.key) - 1);
    strncpy(slots[idx].def.name, name ? name : "Sensore", sizeof(slots[idx].def.name) - 1);
    if (devClass) strncpy(slots[idx].def.devClass, devClass, sizeof(slots[idx].def.devClass) - 1);
    if (unit)     strncpy(slots[idx].def.unit, unit, sizeof(slots[idx].def.unit) - 1);
    slots[idx].def.minVal = minV;
    slots[idx].def.maxVal = maxV;
    slots[idx].currentValue = 0;
    slots[idx].callback = cb;
    return idx;
}

uint8_t EspHaCluster::addSensor(const char* key, const char* name, const char* devClass, const char* unit) {
    return allocEntityCommon(ENT_SENSOR_FLOAT, key, name, devClass, unit, 0, 0, nullptr,
                             _localEntities, _localEntityCount, MAX_LOCAL_ENTITIES);
}

uint8_t EspHaCluster::addBinarySensor(const char* key, const char* name, const char* devClass) {
    return allocEntityCommon(ENT_BINARY_SENSOR, key, name, devClass, "", 0, 1, nullptr,
                             _localEntities, _localEntityCount, MAX_LOCAL_ENTITIES);
}

uint8_t EspHaCluster::addSwitch(const char* key, const char* name, EntityCommandCallback cb) {
    return allocEntityCommon(ENT_SWITCH, key, name, "", "", 0, 1, cb,
                             _localEntities, _localEntityCount, MAX_LOCAL_ENTITIES);
}

uint8_t EspHaCluster::addNumber(const char* key, const char* name, int16_t minVal, int16_t maxVal,
                                const char* unit, EntityCommandCallback cb) {
    return allocEntityCommon(ENT_NUMBER, key, name, "", unit, minVal, maxVal, cb,
                             _localEntities, _localEntityCount, MAX_LOCAL_ENTITIES);
}

uint8_t EspHaCluster::addButton(const char* key, const char* name, EntityCommandCallback cb) {
    return allocEntityCommon(ENT_BUTTON, key, name, "", "", 0, 1, cb,
                             _localEntities, _localEntityCount, MAX_LOCAL_ENTITIES);
}

void EspHaCluster::setSensorFloat(uint8_t idx, float value) {
    if (idx < _localEntityCount) _localEntities[idx].currentValue = static_cast<int32_t>(value * 100.0f);
}
void EspHaCluster::setBinaryState(uint8_t idx, bool active) {
    if (idx < _localEntityCount) _localEntities[idx].currentValue = active ? 1 : 0;
}
void EspHaCluster::setSwitchState(uint8_t idx, bool on) {
    if (idx < _localEntityCount) _localEntities[idx].currentValue = on ? 1 : 0;
}
void EspHaCluster::setNumberValue(uint8_t idx, int16_t value) {
    if (idx < _localEntityCount) _localEntities[idx].currentValue = value;
}
void EspHaCluster::setBatteryStatus(uint8_t percent, uint16_t millivolts) {
    _batteryPct = (percent > 100) ? 100 : percent;
    _batteryMv  = millivolts;
}

bool EspHaCluster::discoverClusterChannelQuick() {
    _discoverReplySeen = false;
    for (uint8_t ch = 1; ch <= 13; ++ch) {
        ClusterRadioHal::setChannel(ch);
        uint8_t dummy = 0;
        uint32_t t0 = millis();
        bool resent = false;
        sendEncryptedPacket(PKT_DISCOVER_PROBE, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr, &dummy, 1, DEFAULT_MAX_TTL, false);

        // FIX: finestra 80ms (prima 16ms): il Leader risponde solo al passaggio successivo del suo loop,
        // quindi la risposta arrivava quando il nodo era gia' passato al canale seguente.
        while ((millis() - t0) < DISCOVER_DWELL_MS) {
            processIncomingFrames();
            if (_discoverReplySeen) {
                Serial.printf("[CLUSTER] Cluster trovato sul canale %u (Leader %08lX)\n",
                              _clusterChannel, static_cast<unsigned long>(_currentLeaderId));
                return true;
            }
            if (!resent && (millis() - t0) >= (DISCOVER_DWELL_MS / 2)) {
                resent = true;
                sendEncryptedPacket(PKT_DISCOVER_PROBE, NODE_ID_BROADCAST, KEY_SLOT_BROADCAST, nullptr, &dummy, 1, DEFAULT_MAX_TTL, false);
            }
            delay(1);
        }
    }
    Serial.println("[CLUSTER] Sweep canali 1..13: nessun Leader/Gateway risponde.");
    return false;
}

bool EspHaCluster::ensurePairedBlocking(uint32_t timeoutMs) {
    if (isPaired()) return true;

    if (_rtcFast.wifiChannel < 1 || _rtcFast.wifiChannel > 13) {
        discoverClusterChannelQuick();
    }

    uint32_t startMs = millis();
    while ((millis() - startMs) < timeoutMs) {
        PayloadPairRequest req;
        memset(&req, 0, sizeof(req));
        req.isGateway = (_cfg.role == CLUSTER_ROLE_GATEWAY) ? 1 : 0;
        req.isEsp32   = LOCAL_IS_ESP32 ? 1 : 0;
        strncpy(req.nodeName, _cfg.nodeName, sizeof(req.nodeName) - 1);
        memcpy(req.macAddr, _localMac, 6);

        sendEncryptedPacket(PKT_PAIR_REQUEST, NODE_ID_LEADER, KEY_SLOT_INSTALL, nullptr,
                            &req, sizeof(req), DEFAULT_MAX_TTL, false);

        uint32_t waitStart = millis();
        while ((millis() - waitStart) < 1200UL) {
            processIncomingFrames();
            if (_identity.hasAssignedNodeKey) {
                return true;
            }
            delay(10);
        }
        // Ogni 3 tentativi senza risposta prova a cercare se il router ha cambiato canale
        discoverClusterChannelQuick();
    }
    return _identity.hasAssignedNodeKey != 0;
}

bool EspHaCluster::pushCompactTelemetry(bool sendSchemaToo, bool waitForAckMailbox, uint32_t ackTimeoutMs) {
    // Se siamo noi stessi il Leader, pubblichiamo direttamente le nostre entita' su MQTT!
    if (_gwState == GW_STATE_LEADER) {
        static RemoteDeviceState sSelfDev;
        memset(&sSelfDev, 0, sizeof(sSelfDev));
        sSelfDev.nodeId      = _localNodeId;
        strncpy(sSelfDev.nodeName, _cfg.nodeName, sizeof(sSelfDev.nodeName) - 1);
        sSelfDev.entityCount = (_localEntityCount <= 8) ? _localEntityCount : 8;
        sSelfDev.batteryPct  = _batteryPct;
        sSelfDev.batteryMv   = _batteryMv;
        sSelfDev.lastRssi    = _routerRssiEma;
        for (uint8_t i = 0; i < sSelfDev.entityCount; ++i) {
            sSelfDev.entities[i] = _localEntities[i].def;
            sSelfDev.values[i]   = _localEntities[i].currentValue;
        }
        if (sendSchemaToo) publishRemoteDeviceDiscovery(sSelfDev);
        publishRemoteDeviceState(sSelfDev);
        return true;
    }

    KeySlot kSlot = _identity.hasAssignedNodeKey ? KEY_SLOT_NODE_KEY : KEY_SLOT_INSTALL;

    if (sendSchemaToo && _localEntityCount > 0) {
        for (uint8_t base = 0; base < _localEntityCount; base += 3) {
            PayloadEntitySchema sch;
            memset(&sch, 0, sizeof(sch));
            strncpy(sch.nodeName, _cfg.nodeName, sizeof(sch.nodeName) - 1);
            sch.totalEntities = _localEntityCount;
            uint8_t cnt = 0;
            for (uint8_t j = 0; j < 3 && (base + j) < _localEntityCount; ++j) {
                sch.defs[j] = _localEntities[base + j].def;
                cnt++;
            }
            sch.countInPacket = cnt;
            sendEncryptedPacket(PKT_ENTITY_SCHEMA, NODE_ID_LEADER, kSlot, nullptr,
                                &sch, sizeof(sch), DEFAULT_MAX_TTL, false);
            delay(3);
        }
    }

    PayloadEntityTelemetry tel;
    memset(&tel, 0, sizeof(tel));
    strncpy(tel.nodeName, _cfg.nodeName, sizeof(tel.nodeName) - 1);
    tel.batteryPct = _batteryPct;
    tel.batteryMv  = _batteryMv;
    tel.entryCount = (_localEntityCount <= 32) ? _localEntityCount : 32;
    for (uint8_t i = 0; i < tel.entryCount; ++i) {
        tel.entries[i].entityIndex = i;
        tel.entries[i].scaledValue = _localEntities[i].currentValue;
    }

    size_t actualLen = 24 + static_cast<size_t>(tel.entryCount) * sizeof(CompactValueEntry);
    _ackReceivedFlag = false;
    sendEncryptedPacket(PKT_ENTITY_TELEMETRY, NODE_ID_LEADER, kSlot, nullptr,
                        &tel, static_cast<uint8_t>(actualLen), DEFAULT_MAX_TTL, waitForAckMailbox);

    if (!waitForAckMailbox) return true;

    uint32_t t0 = millis();
    while ((millis() - t0) < ackTimeoutMs) {
        processIncomingFrames();
        if (_ackReceivedFlag) {
            _rtcFast.txFailStreak = 0;
            ClusterStorage::saveRtcFastState(_rtcFast);
            return true;
        }
        delay(1);
    }

    _rtcFast.txFailStreak++;
    ClusterStorage::saveRtcFastState(_rtcFast);
    return false;
}

void EspHaCluster::sendTelemetryAndDeepSleep(uint32_t sleepSeconds) {
    if (!isPaired()) {
        // Se non ancora accoppiato, attende fino a 20s che l'utente prema "Abilita Pairing (60s)" su HA
        if (!ensurePairedBlocking(20000)) {
            ClusterRadioHal::enterDeepSleep(sleepSeconds);
            return;
        }
        // Appena accoppiato per la prima volta, invia subito lo schema entita' per Auto-Discovery HA!
        pushCompactTelemetry(true, true, 50);
        ClusterRadioHal::enterDeepSleep(sleepSeconds);
        return;
    }

    // Invia lo schema entita' al primo avvio freddo (seqNonce <= 2) o ogni 64 risvegli per resilienza
    bool includeSchema = (_rtcFast.seqNonce <= 3 || (_rtcFast.seqNonce % 64 == 0));
    bool ok = pushCompactTelemetry(includeSchema, true, 45);

    // Se per 2 risvegli di fila non riceve ACK (es. il router domestico ha cambiato canale Wi-Fi!),
    // cerca automaticamente il nuovo canale del cluster e ritrasmette subito!
    if (!ok && _rtcFast.txFailStreak >= 2) {
        if (discoverClusterChannelQuick()) {
            pushCompactTelemetry(true, true, 50);
        }
    }

    ClusterRadioHal::enterDeepSleep(sleepSeconds);
}

// ============================================================================
// IMPLEMENTAZIONE API 2: TUNNEL MQTT TRASPARENTE & NTP REMOTO
// ============================================================================
void EspHaCluster::registerCustomMqttTunnel(const char* cmdTopicFilter,
                                            const char* availabilityTopic,
                                            MqttTunnelCmdCallback onCommandCb,
                                            MqttTunnelRediscoverCallback onHaReconnectCb) {
    _hasLocalCustomTunnel = true;
    memset(_localCmdFilter, 0, sizeof(_localCmdFilter));
    memset(_localAvailTopic, 0, sizeof(_localAvailTopic));
    if (cmdTopicFilter) strncpy(_localCmdFilter, cmdTopicFilter, sizeof(_localCmdFilter) - 1);
    if (availabilityTopic) strncpy(_localAvailTopic, availabilityTopic, sizeof(_localAvailTopic) - 1);
    _localTunnelCmdCb  = onCommandCb;
    _localRediscoverCb = onHaReconnectCb;
}

void EspHaCluster::sendTunnelAck(uint32_t dstNodeId) {
    PayloadEntityCommand ackPkt;
    memset(&ackPkt, 0, sizeof(ackPkt));
    ackPkt.unixEpochUtc = getClusterUnixEpoch();
    TrustedNodeRecord* rec = ClusterStorage::findNode(_whitelist, dstNodeId);
    const uint8_t* replyKey = (rec && !rec->revoked) ? rec->nodeKey : _installKey;
    sendEncryptedPacket(PKT_ACK_MAILBOX, dstNodeId,
                        (rec && !rec->revoked) ? KEY_SLOT_NODE_KEY : KEY_SLOT_INSTALL,
                        replyKey, &ackPkt, sizeof(ackPkt), DEFAULT_MAX_TTL, false);
}

bool EspHaCluster::publishCustomMqtt(const char* topic, const char* payload, bool retained) {
    if (!topic || !payload) return false;

    // Caso 1: Siamo noi stessi il Gateway LEADER -> pubblica direttamente su MQTT!
    if (_gwState == GW_STATE_LEADER) {
        if (!sClusterMqtt.connected()) return false;
        return sClusterMqtt.publish(topic, payload, retained);
    }

    // Caso 2: Siamo un Gateway FOLLOWER -> tunnel cifrato, frammentato con ACK End-to-End + Retry automatico!
    if (_gwState != GW_STATE_FOLLOWER || !_currentLeaderMqttUp) {
        return false;
    }

    size_t totalLen = strlen(payload);
    if (totalLen > (TUNNEL_CHUNK_DATA_MAX * 8U - 2U)) return false;

    uint8_t totalChunks = static_cast<uint8_t>((totalLen == 0) ? 1 : ((totalLen + TUNNEL_CHUNK_DATA_MAX - 1) / TUNNEL_CHUNK_DATA_MAX));
    if (totalChunks > 8) return false;

    // Usa NODE_ID_LEADER cosi' i ripetitori Follower intermedi (es. Presa) rilanciano sempre in Multi-Hop
    // verso il vero Leader attivo anche subito dopo uno step-down!
    uint32_t targetLeader = NODE_ID_LEADER;
    // Usa lo STESSO transferId su tutti i tentativi di retry: cosi' i chunk gia' arrivati al Leader
    // restano salvati nello slot di riassemblaggio e basta ricevere solo l'eventuale chunk mancante!
    uint16_t tid = _nextTunnelTransferId++;
    if (_nextTunnelTransferId == 0) _nextTunnelTransferId = 1;

    for (uint8_t attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0 && _cfg.maxTxPower && _cfg.adaptiveTxPower) {
            // Boost istantaneo potenza TX se il primo invio non ha ricevuto ACK entro 48 ms!
            float boostDbm = (attempt == 1) ? 18.0f : 20.5f;
            if (_followerTxDbm < boostDbm) {
                _followerTxDbm = boostDbm;
                _lastAdaptiveTxEvalMs = millis();
                ClusterRadioHal::setTxPowerDbm(_followerTxDbm);
            }
        }
        _ackReceivedFlag = false;

        bool txOk = true;
        for (uint8_t c = 0; c < totalChunks; ++c) {
            PayloadTunnelMqttPub pkt;
            memset(&pkt, 0, sizeof(pkt));
            pkt.transferId  = tid;
            pkt.chunkIndex  = c;
            pkt.totalChunks = totalChunks;
            pkt.retained    = retained ? 1 : 0;
            if (c == 0) {
                strncpy(pkt.topic, topic, sizeof(pkt.topic) - 1);
            }

            size_t offset = static_cast<size_t>(c) * TUNNEL_CHUNK_DATA_MAX;
            size_t rem    = (totalLen > offset) ? (totalLen - offset) : 0;
            uint8_t dLen  = static_cast<uint8_t>((rem > TUNNEL_CHUNK_DATA_MAX) ? TUNNEL_CHUNK_DATA_MAX : rem);
            pkt.dataLen   = dLen;
            if (dLen > 0) {
                memcpy(pkt.data, payload + offset, dLen);
            }

            bool isLastChunk = (c + 1 == totalChunks);
            size_t wireLen = sizeof(PayloadTunnelMqttPub) - sizeof(pkt.data) + dLen;
            if (!sendEncryptedPacket(PKT_TUNNEL_MQTT_PUB, targetLeader, KEY_SLOT_NODE_KEY, nullptr,
                                     &pkt, static_cast<uint8_t>(wireLen), DEFAULT_MAX_TTL, isLastChunk)) {
                txOk = false;
                break;
            }
            if (!isLastChunk) {
                for (uint8_t w = 0; w < 10; ++w) {
                    delay(1);
                    processIncomingFrames();
                    if (_ackReceivedFlag) {
                        _leaderTunnelAckSeen = true;
                        return true; // Slot completato in anticipo durante un retry cumulativo!
                    }
                }
            }
        }

        if (txOk) {
            uint32_t waitStart = millis();
            while ((millis() - waitStart) < 48UL) {
                processIncomingFrames();
                if (_ackReceivedFlag) {
                    _leaderTunnelAckSeen = true;
                    return true;
                }
                delay(1);
            }
        }
        // Se il Leader non supporta ancora gli ACK del tunnel (firmware vecchio), non triplicare i messaggi di Discovery
        if (!_leaderTunnelAckSeen && retained && totalChunks > 3) {
            return txOk;
        }
    }

    if (_leaderTunnelAckSeen) {
        _peerLinkQualityPct = (_peerLinkQualityPct > 20) ? (_peerLinkQualityPct - 20) : 0;
    }
    return true;
}

bool EspHaCluster::performLocalOneShotNtp(uint32_t& outEpochUtc, uint32_t timeoutMs) {
    if (!ClusterRadioHal::isRouterConnected()) return false;

#if defined(ESP32)
    if (esp_sntp_enabled()) esp_sntp_stop();
    setenv("TZ", _cfg.timezonePosix, 1);
    tzset();
    configTzTime(_cfg.timezonePosix, _cfg.ntpServer1, _cfg.ntpServer2);

    uint32_t t0 = millis();
    bool ok = false;
    while ((millis() - t0) < timeoutMs) {
        if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            time_t nowEp = 0;
            time(&nowEp);
            if (nowEp > 1700000000L) {
                outEpochUtc = static_cast<uint32_t>(nowEp);
                ok = true;
                break;
            }
        }
        delay(80);
    }
    if (esp_sntp_enabled()) esp_sntp_stop();
    return ok;

#elif defined(ESP8266)
    sntp_stop();
    configTime(_cfg.timezonePosix, _cfg.ntpServer1, _cfg.ntpServer2);
    uint32_t t0 = millis();
    bool ok = false;
    while ((millis() - t0) < timeoutMs) {
        time_t nowEp = time(nullptr);
        if (nowEp > 1700000000L) {
            outEpochUtc = static_cast<uint32_t>(nowEp);
            ok = true;
            break;
        }
        delay(80);
    }
    sntp_stop();
    return ok;
#endif
}

bool EspHaCluster::requestClusterNtpEpoch(uint32_t& outUnixEpochUtc, uint32_t timeoutMs) {
    // Se siamo il Leader connesso al Router -> query NTP one-shot diretta
    if (_gwState == GW_STATE_LEADER) {
        bool ok = performLocalOneShotNtp(outUnixEpochUtc, timeoutMs);
        if (ok) setLocalReferenceEpoch(outUnixEpochUtc);
        return ok;
    }

    // Se siamo un Gateway Follower (scollegato dal Router!) -> chiedi al Leader via ESP-NOW cifrato!
    if (_gwState == GW_STATE_FOLLOWER && _currentLeaderId != 0) {
        PayloadTimeSync req = {1, 0, 0};
        _pendingTimeRsp = true;
        _receivedTimeRspOk = false;
        sendEncryptedPacket(PKT_TIME_SYNC_REQ, NODE_ID_LEADER, KEY_SLOT_NODE_KEY, nullptr,
                            &req, sizeof(req), DEFAULT_MAX_TTL, false);

        uint32_t t0 = millis();
        while ((millis() - t0) < timeoutMs) {
            processIncomingFrames();
            if (!_pendingTimeRsp) {
                if (_receivedTimeRspOk && _receivedTimeRspEpoch > 1700000000UL) {
                    outUnixEpochUtc = _receivedTimeRspEpoch;
                    return true;
                }
                return false;
            }
            delay(25);
        }
        _pendingTimeRsp = false;
    }
    return false;
}

} // namespace esphacluster
