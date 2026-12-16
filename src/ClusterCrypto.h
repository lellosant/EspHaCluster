#ifndef CLUSTER_CRYPTO_H
#define CLUSTER_CRYPTO_H

#include <Arduino.h>
#include "ClusterProtocol.h"

namespace esphacluster {

class ClusterCrypto {
public:
    // Calcola SHA-256 (32 byte) su un buffer arbitrario
    static void sha256(const uint8_t* data, size_t len, uint8_t outHash[32]);

    // Deriva due chiavi distinte a 256 bit (InstallKey e BroadcastKey) dalla passphrase utente e dal networkId
    static void deriveNetworkKeys(const char* passphrase, uint8_t networkId,
                                  uint8_t outInstallKey[32], uint8_t outBroadcastKey[32]);

    // Genera 32 byte casuali crittografici usando il TRNG hardware di ESP32 / ESP8266
    static void generateRandomKey(uint8_t outKey[32]);

    // Costruisce il Nonce univoco a 96 bit (12 byte) dall'header del pacchetto
    static void buildNonceFromHeader(const FrameHeader& hdr, uint8_t outNonce[12]);

    // Cifra e autentica (ChaCha20-Poly1305 AEAD RFC 8439, tag troncato a 64 bit):
    // - key: 32 byte
    // - hdr: 20 byte (usati come Associated Authenticated Data - AAD, quindi nessuno puo' alterare mittente/tipo/TTLexc)
    // - plaintext -> ciphertext (stessa lunghezza plainLen)
    // - outTag: 8 byte
    static void encryptAEAD(const uint8_t key[32], const FrameHeader& hdr,
                            const uint8_t* plaintext, size_t plainLen,
                            uint8_t* outCiphertext, uint8_t outTag[AUTH_TAG_LEN]);

    // Verifica in tempo costante il tag AEAD a 128-bit e decifra; restituisce false se manomesso o chiave errata!
    static bool decryptAEAD(const uint8_t key[32], const FrameHeader& hdr,
                            const uint8_t* ciphertext, size_t cipherLen,
                            const uint8_t inTag[AUTH_TAG_LEN], uint8_t* outPlaintext);

    // Esegue l'auto-test crittografico ufficiale IETF RFC 8439 Section 2.8.2 (ChaCha20-Poly1305 AEAD 128-bit tag)
    static bool selfTestRfc8439();
};

} // namespace esphacluster

#endif // CLUSTER_CRYPTO_H
