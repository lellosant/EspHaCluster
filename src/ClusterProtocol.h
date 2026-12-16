#ifndef CLUSTER_PROTOCOL_H
#define CLUSTER_PROTOCOL_H

#include <Arduino.h>

namespace esphacluster {

// ============================================================================
// COSTANTI PROTOCOLLO BINARIO (COMPATIBILE ESP8266 & ESP32 <= 250 BYTE MTU)
// ============================================================================
static const uint8_t  PROTOCOL_MAGIC_VER       = 0xE8;
static const size_t   ESPNOW_MAX_FRAME_LEN     = 250;
static const size_t   AUTH_TAG_LEN             = 16;  // Full 128-bit IETF RFC 8439 Poly1305 AEAD tag (zero truncation!)
static const size_t   KEY_LEN                  = 32;  // 256-bit symmetric key
static const uint8_t  DEFAULT_MAX_TTL          = 3;   // Fino a 3 salti Multi-Hop tra Gateway

static const uint32_t NODE_ID_BROADCAST        = 0xFFFFFFFFUL;
static const uint32_t NODE_ID_LEADER           = 0x00000000UL; // Indirizzo virtuale "Qualsiasi Leader attivo"

// Modalita' chiave usata nell'header (2 bit in flags)
enum KeySlot : uint8_t {
    KEY_SLOT_BROADCAST = 0,  // Chiave broadcast cluster derivata da INSTALL_PASSPHRASE
    KEY_SLOT_INSTALL   = 1,  // Chiave di pairing derivata da INSTALL_PASSPHRASE
    KEY_SLOT_NODE_KEY  = 2   // Chiave univoca assegnata al singolo nodo durante il Pairing
};

// Tipi di pacchetto del protocollo
enum PacketType : uint8_t {
    PKT_DISCOVER_PROBE   = 0x01, // Ricerca rapida del canale attivo del cluster (da Leaf o nuovo Gateway)
    PKT_DISCOVER_REPLY   = 0x02, // Risposta col canale Wi-Fi corrente e ID Leader
    PKT_LEADER_HEARTBEAT = 0x03, // Battito 1Hz del Leader (score, stato MQTT, orario Unix, canale)
    PKT_ELECTION_CLAIM   = 0x04, // Candidatura durante elezione / failover con LeaderScore
    PKT_PAIR_REQUEST     = 0x05, // Richiesta di accoppiamento nuovo nodo (cifrata con KEY_SLOT_INSTALL)
    PKT_PAIR_RESPONSE    = 0x06, // Consegna NODE_KEY univoca a 256 bit (attiva solo nei 60s di Pairing HA!)
    PKT_WHITELIST_SYNC   = 0x07, // Sincronizzazione nodo aggiunto/revocato tra Leader e tutti i Gateway Standby
    PKT_ENTITY_SCHEMA    = 0x08, // Registrazione compatta entita' HA di un nodo Leaf/Gateway semplice
    PKT_ENTITY_TELEMETRY = 0x09, // Invio valori sensori + batteria (1 pacchetto singolo <= 20ms!)
    PKT_ENTITY_CMD       = 0x0A, // Comando da HA verso entita' nodo (o incapsulato nell'ACK per nodi a batteria)
    PKT_ACK_MAILBOX      = 0x0B, // ACK immediato a nodo Leaf (con eventuale comando HA in attesa nella Mailbox!)
    PKT_TUNNEL_SUB_REG   = 0x0C, // Registrazione prefisso topic comandi MQTT di un Gateway Follower (es. PortaGalline)
    PKT_TUNNEL_MQTT_PUB  = 0x0D, // Tunneling chunked di payload MQTT arbitrari (Follower -> Leader -> Broker HA)
    PKT_TUNNEL_MQTT_CMD  = 0x0E, // Inoltro messaggio comando MQTT ricevuto dal Leader verso il Gateway Follower
    PKT_TIME_SYNC_REQ    = 0x0F, // Richiesta orario NTP da un Gateway Follower (senza Wi-Fi router) verso il Leader
    PKT_TIME_SYNC_RSP    = 0x10  // Risposta del Leader con epoch UTC aggiornato da NTP
};

// Tipi di entita' compatte supportate nativamente per sensori a batteria e gateway rapidi
enum CompactEntityType : uint8_t {
    ENT_SENSOR_FLOAT     = 1, // Valore float * 100 (es. temperatura, umidita', tensione)
    ENT_BINARY_SENSOR    = 2, // 0 = OFF, 1 = ON (es. movimento, porta, perdite acqua)
    ENT_SWITCH           = 3, // Interruttore bidirezionale ON/OFF
    ENT_NUMBER           = 4, // Valore numerico configurabile da HA (int16)
    ENT_BUTTON           = 5  // Pulsante comando da HA
};

#pragma pack(push, 1)

// Header fisso di 20 byte autenticato come Associated Data (AAD) in ChaCha20-Poly1305
struct FrameHeader {
    uint8_t  magicVer;      // PROTOCOL_MAGIC_VER (0xE7)
    uint8_t  networkId;     // ID rete (0..255) per filtro rapido hardware/software
    uint8_t  pktType;       // PacketType
    uint8_t  flags;         // [0..1]: ttl (0..3) | [2..3]: KeySlot | [4]: ackReq | [5]: isBattery | [6]: isEsp32
    uint32_t srcNodeId;     // ID univoco mittente Originale (ultimi 4 byte MAC)
    uint32_t dstNodeId;     // ID destinatario finale (NODE_ID_BROADCAST, NODE_ID_LEADER o NodeId specifico)
    uint32_t seqNonce;      // Contatore monotono a 32-bit anti-replay
    uint16_t bootCount;     // Contatore riavvii persistente (completa il Nonce a 96 bit senza collisioni!)
    uint8_t  hopCount;      // Numero di salti effettuati (0 = diretto)
    uint8_t  payloadLen;    // Lunghezza ciphertext (0..222)
};

static const size_t MAX_CIPHERTEXT_LEN = ESPNOW_MAX_FRAME_LEN - sizeof(FrameHeader) - AUTH_TAG_LEN; // 214 byte

// Payload PKT_LEADER_HEARTBEAT & PKT_ELECTION_CLAIM
struct PayloadHeartbeat {
    uint16_t leaderScore;       // Punteggio stabilita' (0..1000)
    int8_t   routerRssiEma;     // RSSI medio verso il router
    uint8_t  wifiChannel;       // Canale radio Wi-Fi del router
    uint8_t  mqttConnected;     // 1 = connesso a Home Assistant MQTT, 0 = disconnesso
    uint8_t  pairingOpenSec;    // Secondi residui finestra Pairing HA (0 = chiuso)
    uint16_t sessionSalt;       // Salt casuale TRNG generato dal Leader contro reset Flash
    uint32_t unixEpochUtc;      // Timestamp UTC condiviso nel cluster (0 se non ancora noto)
    char     leaderName[20];    // Nome leggibile del Gateway Leader
};

// Payload PKT_DISCOVER_REPLY
struct PayloadDiscoverReply {
    uint8_t  wifiChannel;
    uint32_t leaderNodeId;
    uint16_t leaderScore;
};

// Payload PKT_PAIR_REQUEST
struct PayloadPairRequest {
    uint8_t  isGateway;         // 1 = Gateway, 0 = Nodo a batteria / satellite
    uint8_t  isEsp32;           // 1 = ESP32, 0 = ESP8266
    char     nodeName[24];
    uint8_t  macAddr[6];
};

// Payload PKT_PAIR_RESPONSE
struct PayloadPairResponse {
    uint8_t  accepted;          // 1 = Accoppiato, 0 = Rifiutato (es. finestra Pairing chiusa)
    uint8_t  assignedChannel;
    uint8_t  nodeKey[KEY_LEN];  // Chiave esclusiva a 256 bit generata dal Leader per questo nodo!
};

// Payload PKT_WHITELIST_SYNC (sincronizza accoppiamenti e revoche su tutti i Gateway Standby)
struct PayloadWhitelistSync {
    uint8_t  action;            // 1 = ADD/UPDATE nodo, 2 = REVOKE/BAN nodo
    uint32_t targetNodeId;
    uint8_t  isGateway;
    char     nodeName[20];
    uint8_t  nodeKey[KEY_LEN];
};

// Descrittore singola entita' in PKT_ENTITY_SCHEMA
struct CompactEntityDef {
    uint8_t  entityIndex;       // 0..15
    uint8_t  entityType;        // CompactEntityType
    char     key[12];           // es. "temp"
    char     name[20];          // es. "Temperatura Serra"
    char     devClass[14];      // es. "temperature", "motion", "door", ""
    char     unit[8];           // es. "°C", "%", "V", ""
    int16_t  minVal;            // Per ENT_NUMBER
    int16_t  maxVal;            // Per ENT_NUMBER
};

// Payload PKT_ENTITY_SCHEMA (1 messaggio per registrare un blocco di entita' del nodo)
struct PayloadEntitySchema {
    char     nodeName[20];
    uint8_t  totalEntities;
    uint8_t  countInPacket;
    CompactEntityDef defs[3];   // Fino a 3 definizioni complete per pacchetto (3 * 60 + 22 = 202 B <= 222 B)
};

// Singolo valore telemetrico in PKT_ENTITY_TELEMETRY (5 byte per sensore -> fino a 38 sensori in 1 pacchetto!)
struct CompactValueEntry {
    uint8_t  entityIndex;
    int32_t  scaledValue;       // Per float: valore * 100; per switch/binary: 0 o 1
};

struct PayloadEntityTelemetry {
    char     nodeName[20];
    uint8_t  batteryPct;        // 0..100 (255 = alimentato a rete, nessuna batteria)
    uint16_t batteryMv;         // Tensione batteria in mV (0 se alimentato a rete)
    uint8_t  entryCount;
    CompactValueEntry entries[32];
};

// Payload PKT_ENTITY_CMD & comando incapsulato in PKT_ACK_MAILBOX
struct PayloadEntityCommand {
    uint8_t  hasCommand;        // 1 = c'e' un comando da eseguire, 0 = semplice ACK vuoto
    uint8_t  entityIndex;
    int32_t  scaledValue;
    uint32_t unixEpochUtc;      // Permette anche ai nodi a batteria di sapere l'ora esatta nell'ACK!
};

// Payload PKT_TUNNEL_SUB_REG (registra il topic comandi e il topic LWT di un Gateway Follower)
struct PayloadTunnelSubReg {
    char     nodeName[20];
    char     cmdTopicFilter[48]; // es. "portagalline/cmd/+"
    char     availTopic[48];     // es. "portagalline/availability"
};

static const size_t TUNNEL_CHUNK_DATA_MAX = 144;

// Payload PKT_TUNNEL_MQTT_PUB (trasporto frammentato di messaggi MQTT lunghi fino a ~1.15 KB)
struct PayloadTunnelMqttPub {
    uint16_t transferId;
    uint8_t  chunkIndex;
    uint8_t  totalChunks;
    uint8_t  retained;
    char     topic[56];          // Presente nel chunk 0
    uint8_t  dataLen;
    uint8_t  data[TUNNEL_CHUNK_DATA_MAX]; // 62 + 144 = 206 byte <= 214 byte MAX_CIPHERTEXT_LEN!
};

// Payload PKT_TUNNEL_MQTT_CMD (inoltro comando da HA -> Leader -> Gateway Follower)
struct PayloadTunnelMqttCmd {
    char     topic[64];
    char     payload[64];
};

// Payload PKT_TIME_SYNC_REQ / RSP
struct PayloadTimeSync {
    uint8_t  forceFreshNtp;     // 1 = richiede al Leader una query NTP fresca a Internet
    uint8_t  success;           // 1 = epoch valido ottenuto da NTP
    uint32_t unixEpochUtc;
};

#pragma pack(pop)

// Helper manipolazione flags nell'header
inline uint8_t makeFrameFlags(uint8_t ttl, KeySlot slot, bool ackReq, bool isBattery, bool isEsp32) {
    return (ttl & 0x03) |
           ((static_cast<uint8_t>(slot) & 0x03) << 2) |
           (ackReq ? 0x10 : 0x00) |
           (isBattery ? 0x20 : 0x00) |
           (isEsp32 ? 0x40 : 0x00);
}

inline uint8_t getFrameTtl(uint8_t flags)       { return flags & 0x03; }
inline KeySlot getFrameKeySlot(uint8_t flags)   { return static_cast<KeySlot>((flags >> 2) & 0x03); }
inline bool    getFrameAckReq(uint8_t flags)    { return (flags & 0x10) != 0; }
inline bool    getFrameIsBattery(uint8_t flags) { return (flags & 0x20) != 0; }
inline bool    getFrameIsEsp32(uint8_t flags)   { return (flags & 0x40) != 0; }
inline void    setFrameTtl(uint8_t& flags, uint8_t newTtl) {
    flags = (flags & ~0x03) | (newTtl & 0x03);
}

} // namespace esphacluster

#endif // CLUSTER_PROTOCOL_H
