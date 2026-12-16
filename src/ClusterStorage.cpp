#include "ClusterStorage.h"
#include <string.h>

#if defined(ESP32)
  #include <Preferences.h>
  #include <esp_system.h>
  static Preferences sClusterPrefs;
  RTC_DATA_ATTR static esphacluster::RtcFastState sEsp32RtcFast = {0, 0, 0, 0, 0};
#elif defined(ESP8266)
  #include <LittleFS.h>
  extern "C" {
    #include <user_interface.h>
  }
#endif

namespace esphacluster {

static const uint32_t STORAGE_MAGIC  = 0xE5C10001UL;
static const uint32_t RTC_FAST_MAGIC = 0xE5FA5701UL;

#pragma pack(push, 1)
struct PersistedNodeEntry {
    uint32_t nodeId;
    uint8_t  isGateway;
    uint8_t  revoked;
    char     nodeName[20];
    uint8_t  nodeKey[KEY_LEN];
};
#pragma pack(pop)

void ClusterStorage::begin() {
#if defined(ESP32)
    sClusterPrefs.begin("esphaclust", false);
#elif defined(ESP8266)
    LittleFS.begin();
#endif
}

static bool readRtcMemory(RtcFastState& out) {
#if defined(ESP32)
    // Riusa bootCount da RTC RAM SOLO su vero risveglio da Deep Sleep (evita collisioni nonce dopo reset/upload!)
    if (esp_reset_reason() == ESP_RST_DEEPSLEEP && sEsp32RtcFast.magic == RTC_FAST_MAGIC) {
        out = sEsp32RtcFast;
        return true;
    }
    return false;
#elif defined(ESP8266)
    const rst_info* rinfo = ESP.getResetInfoPtr();
    if (rinfo && rinfo->reason == REASON_DEEP_SLEEP_AWAKE) {
        RtcFastState tmp;
        if (ESP.rtcUserMemoryRead(64, reinterpret_cast<uint32_t*>(&tmp), sizeof(RtcFastState))) {
            if (tmp.magic == RTC_FAST_MAGIC) {
                out = tmp;
                return true;
            }
        }
    }
    return false;
#else
    (void)out;
    return false;
#endif
}

void ClusterStorage::saveRtcFastState(const RtcFastState& rtcState) {
#if defined(ESP32)
    sEsp32RtcFast = rtcState;
#elif defined(ESP8266)
    RtcFastState copy = rtcState;
    ESP.rtcUserMemoryWrite(64, reinterpret_cast<uint32_t*>(&copy), sizeof(RtcFastState));
#else
    (void)rtcState;
#endif
}

static void saveLocalIdentityToFlash(const LocalIdentityStore& id) {
#if defined(ESP32)
    sClusterPrefs.putBytes("loc_id", &id, sizeof(LocalIdentityStore));
#elif defined(ESP8266)
    File f = LittleFS.open("/ehc_id.bin", "w");
    if (f) {
        f.write(reinterpret_cast<const uint8_t*>(&id), sizeof(LocalIdentityStore));
        f.close();
    }
#endif
}

void ClusterStorage::loadOrInitIdentity(LocalIdentityStore& outId, RtcFastState& outRtc) {
    memset(&outId, 0, sizeof(outId));
    bool loadedFlash = false;

#if defined(ESP32)
    if (sClusterPrefs.getBytesLength("loc_id") == sizeof(LocalIdentityStore)) {
        sClusterPrefs.getBytes("loc_id", &outId, sizeof(LocalIdentityStore));
        if (outId.magic == STORAGE_MAGIC) loadedFlash = true;
    }
#elif defined(ESP8266)
    if (LittleFS.exists("/ehc_id.bin")) {
        File f = LittleFS.open("/ehc_id.bin", "r");
        if (f && f.size() == sizeof(LocalIdentityStore)) {
            f.read(reinterpret_cast<uint8_t*>(&outId), sizeof(LocalIdentityStore));
            if (outId.magic == STORAGE_MAGIC) loadedFlash = true;
        }
        if (f) f.close();
    }
#endif

    if (!loadedFlash) {
        memset(&outId, 0, sizeof(outId));
        outId.magic = STORAGE_MAGIC;
        outId.hasAssignedNodeKey = 0;
        outId.bootCount = 1;
        saveLocalIdentityToFlash(outId);
    }

    // Se ci siamo svegliati da Deep Sleep, la RTC RAM e' intatta -> NON incrementiamo bootCount in Flash!
    if (readRtcMemory(outRtc)) {
        outId.bootCount = outRtc.bootCount;
    } else {
        // Cold boot / Power-on reset: incrementiamo bootCount in Flash per garantire Nonce mai ripetuti!
        outId.bootCount++;
        if (outId.bootCount == 0) outId.bootCount = 1;
        saveLocalIdentityToFlash(outId);

        outRtc.magic = RTC_FAST_MAGIC;
        outRtc.wifiChannel = 0;
        outRtc.txFailStreak = 0;
        outRtc.bootCount = outId.bootCount;
        outRtc.seqNonce = 1;
        saveRtcFastState(outRtc);
    }
}

void ClusterStorage::saveAssignedNodeKey(const uint8_t newKey[KEY_LEN], LocalIdentityStore& ioId) {
    memcpy(ioId.ownNodeKey, newKey, KEY_LEN);
    ioId.hasAssignedNodeKey = 1;
    ioId.magic = STORAGE_MAGIC;
    saveLocalIdentityToFlash(ioId);
}

void ClusterStorage::loadWhitelist(TrustedNodeRecord list[MAX_TRUSTED_NODES]) {
    memset(list, 0, sizeof(TrustedNodeRecord) * MAX_TRUSTED_NODES);
    PersistedNodeEntry raw[MAX_TRUSTED_NODES];
    memset(raw, 0, sizeof(raw));
    bool ok = false;

#if defined(ESP32)
    size_t len = sClusterPrefs.getBytesLength("wlist");
    if (len == sizeof(raw)) {
        sClusterPrefs.getBytes("wlist", raw, sizeof(raw));
        ok = true;
    }
#elif defined(ESP8266)
    if (LittleFS.exists("/ehc_wl.bin")) {
        File f = LittleFS.open("/ehc_wl.bin", "r");
        if (f && f.size() == sizeof(raw)) {
            f.read(reinterpret_cast<uint8_t*>(raw), sizeof(raw));
            ok = true;
        }
        if (f) f.close();
    }
#endif

    if (ok) {
        for (size_t i = 0; i < MAX_TRUSTED_NODES; ++i) {
            list[i].nodeId    = raw[i].nodeId;
            list[i].isGateway = raw[i].isGateway;
            list[i].revoked   = raw[i].revoked;
            memcpy(list[i].nodeName, raw[i].nodeName, sizeof(list[i].nodeName));
            list[i].nodeName[sizeof(list[i].nodeName) - 1] = '\0';
            memcpy(list[i].nodeKey, raw[i].nodeKey, KEY_LEN);
        }
    }
}

void ClusterStorage::saveWhitelist(const TrustedNodeRecord list[MAX_TRUSTED_NODES]) {
    PersistedNodeEntry raw[MAX_TRUSTED_NODES];
    memset(raw, 0, sizeof(raw));
    for (size_t i = 0; i < MAX_TRUSTED_NODES; ++i) {
        raw[i].nodeId    = list[i].nodeId;
        raw[i].isGateway = list[i].isGateway;
        raw[i].revoked   = list[i].revoked;
        memcpy(raw[i].nodeName, list[i].nodeName, sizeof(raw[i].nodeName));
        memcpy(raw[i].nodeKey, list[i].nodeKey, KEY_LEN);
    }

#if defined(ESP32)
    sClusterPrefs.putBytes("wlist", raw, sizeof(raw));
#elif defined(ESP8266)
    File f = LittleFS.open("/ehc_wl.bin", "w");
    if (f) {
        f.write(reinterpret_cast<const uint8_t*>(raw), sizeof(raw));
        f.close();
    }
#endif
}

TrustedNodeRecord* ClusterStorage::findNode(TrustedNodeRecord list[MAX_TRUSTED_NODES], uint32_t nodeId) {
    if (nodeId == 0 || nodeId == NODE_ID_BROADCAST) return nullptr;
    for (size_t i = 0; i < MAX_TRUSTED_NODES; ++i) {
        if (list[i].nodeId == nodeId) {
            return &list[i];
        }
    }
    return nullptr;
}

bool ClusterStorage::upsertTrustedNode(TrustedNodeRecord list[MAX_TRUSTED_NODES],
                                       uint32_t nodeId, bool isGateway, const char* name,
                                       const uint8_t key[KEY_LEN]) {
    TrustedNodeRecord* existing = findNode(list, nodeId);
    if (existing) {
        existing->isGateway = isGateway ? 1 : 0;
        existing->revoked = 0;
        if (name && name[0] != '\0') {
            strncpy(existing->nodeName, name, sizeof(existing->nodeName) - 1);
            existing->nodeName[sizeof(existing->nodeName) - 1] = '\0';
        }
        memcpy(existing->nodeKey, key, KEY_LEN);
        saveWhitelist(list);
        return true;
    }

    // Cerca uno slot libero (o riusa il piu' vecchio revocato se piena)
    int freeIdx = -1;
    int revokedIdx = -1;
    for (size_t i = 0; i < MAX_TRUSTED_NODES; ++i) {
        if (list[i].nodeId == 0) {
            freeIdx = static_cast<int>(i);
            break;
        }
        if (list[i].revoked && revokedIdx < 0) {
            revokedIdx = static_cast<int>(i);
        }
    }

    int target = (freeIdx >= 0) ? freeIdx : revokedIdx;
    if (target < 0) return false;

    memset(&list[target], 0, sizeof(TrustedNodeRecord));
    list[target].nodeId = nodeId;
    list[target].isGateway = isGateway ? 1 : 0;
    list[target].revoked = 0;
    strncpy(list[target].nodeName, name ? name : "Nodo", sizeof(list[target].nodeName) - 1);
    memcpy(list[target].nodeKey, key, KEY_LEN);
    saveWhitelist(list);
    return true;
}

bool ClusterStorage::revokeNode(TrustedNodeRecord list[MAX_TRUSTED_NODES], uint32_t nodeId) {
    TrustedNodeRecord* rec = findNode(list, nodeId);
    if (rec) {
        rec->revoked = 1;
        memset(rec->nodeKey, 0, KEY_LEN);
        saveWhitelist(list);
        return true;
    }

    // Anche se il nodo era in modalita' auto-trust, creiamo un record esplicito di BAN/REVOCA!
    uint8_t zeroKey[KEY_LEN] = {0};
    if (upsertTrustedNode(list, nodeId, false, "REVOCATO", zeroKey)) {
        TrustedNodeRecord* banned = findNode(list, nodeId);
        if (banned) {
            banned->revoked = 1;
            saveWhitelist(list);
            return true;
        }
    }
    return false;
}

bool ClusterStorage::checkAndUpdateAntiReplay(TrustedNodeRecord& rec, uint16_t pktBootCount, uint32_t pktSeqNonce) {
    // Primo pacchetto visto da questo nodo dopo il riavvio del Gateway
    if (rec.lastBootCount == 0 && rec.lastSeqNonce == 0) {
        rec.lastBootCount = pktBootCount;
        rec.lastSeqNonce  = pktSeqNonce;
        rec.replayBitmap  = 1UL;
        return true;
    }

    // Se il nodo remoto si e' riavviato (nuovo bootCount maggiore, gestendo wrap-around a 16 bit)
    int16_t bootDiff = static_cast<int16_t>(pktBootCount - rec.lastBootCount);
    if (bootDiff > 0) {
        rec.lastBootCount = pktBootCount;
        rec.lastSeqNonce  = pktSeqNonce;
        rec.replayBitmap  = 1UL;
        return true;
    }
    if (bootDiff < 0) {
        // Replay di una sessione precedente del nodo -> SCARTA!
        return false;
    }

    // Stessa sessione di boot: finestra scorrevole Anti-Replay a 32 pacchetti (stile RFC 6479 / WireGuard).
    // Indispensabile nel Multi-Hop: se il chunk N+1 arriva diretto prima che il ripetitore inoltri il chunk N,
    // il chunk N viene accettato regolarmente invece di essere scartato come replay!
    if (pktSeqNonce > rec.lastSeqNonce) {
        uint32_t shift = pktSeqNonce - rec.lastSeqNonce;
        if (shift >= 32UL) {
            rec.replayBitmap = 1UL;
        } else {
            rec.replayBitmap = (rec.replayBitmap << shift) | 1UL;
        }
        rec.lastSeqNonce = pktSeqNonce;
        return true;
    }

    uint32_t backDiff = rec.lastSeqNonce - pktSeqNonce;
    if (backDiff >= 32UL) {
        return false; // Fuori finestra (>32 pacchetti indietro)
    }
    uint32_t bit = (1UL << backDiff);
    if ((rec.replayBitmap & bit) != 0) {
        return false; // Gia' ricevuto -> vero Replay/Duplicato bloccato!
    }
    rec.replayBitmap |= bit;
    return true;
}

} // namespace esphacluster
