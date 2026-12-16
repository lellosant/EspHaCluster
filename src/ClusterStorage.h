#ifndef CLUSTER_STORAGE_H
#define CLUSTER_STORAGE_H

#include <Arduino.h>
#include "ClusterProtocol.h"

namespace esphacluster {

#if defined(ESP32)
static const size_t MAX_TRUSTED_NODES = 24;
#else
static const size_t MAX_TRUSTED_NODES = 12;
#endif

struct TrustedNodeRecord {
    uint32_t nodeId;            // 0 = slot libero
    uint8_t  isGateway;
    uint8_t  revoked;           // 1 = nodo bannato/revocato da Home Assistant!
    char     nodeName[20];
    uint8_t  nodeKey[KEY_LEN];  // Chiave simmetrica dedicata 256-bit

    // Stato runtime Anti-Replay con finestra scorrevole a 32 pacchetti per Multi-Hop (in RAM)
    uint16_t lastBootCount;
    uint32_t lastSeqNonce;
    uint32_t replayBitmap;
    uint32_t lastSeenMs;
    int8_t   lastRssi;
};

// Stato rapido conservato in RTC Memory durante il Deep Sleep (0 scritture Flash al risveglio!)
struct RtcFastState {
    uint32_t magic;
    uint8_t  wifiChannel;
    uint8_t  txFailStreak;
    uint16_t bootCount;
    uint32_t seqNonce;
};

struct LocalIdentityStore {
    uint32_t magic;
    uint8_t  hasAssignedNodeKey; // 1 = ha ricevuto una NODE_KEY dedicata durante il Pairing
    uint16_t bootCount;
    uint8_t  ownNodeKey[KEY_LEN];
};

class ClusterStorage {
public:
    static void begin();

    // Identita' locale e bootCount anti-replay
    static void loadOrInitIdentity(LocalIdentityStore& outId, RtcFastState& outRtc);
    static void saveAssignedNodeKey(const uint8_t newKey[KEY_LEN], LocalIdentityStore& ioId);
    static void saveRtcFastState(const RtcFastState& rtcState);

    // Gestione Whitelist Nodi Accoppiati / Revocati (usata dai Gateway)
    static void loadWhitelist(TrustedNodeRecord list[MAX_TRUSTED_NODES]);
    static void saveWhitelist(const TrustedNodeRecord list[MAX_TRUSTED_NODES]);

    static TrustedNodeRecord* findNode(TrustedNodeRecord list[MAX_TRUSTED_NODES], uint32_t nodeId);
    static bool upsertTrustedNode(TrustedNodeRecord list[MAX_TRUSTED_NODES],
                                  uint32_t nodeId, bool isGateway, const char* name,
                                  const uint8_t key[KEY_LEN]);
    static bool revokeNode(TrustedNodeRecord list[MAX_TRUSTED_NODES], uint32_t nodeId);

    // Verifica e aggiorna la finestra Anti-Replay per un nodo sorgente
    static bool checkAndUpdateAntiReplay(TrustedNodeRecord& rec, uint16_t pktBootCount, uint32_t pktSeqNonce);
};

} // namespace esphacluster

#endif // CLUSTER_STORAGE_H
