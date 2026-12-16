#include "ClusterCrypto.h"
#include <string.h>

#if defined(ESP32)
  #include <esp_system.h>
#elif defined(ESP8266)
  extern "C" {
    #include <user_interface.h>
  }
#endif

namespace esphacluster {

// ============================================================================
// 1. SHA-256 COMPACT IMPLEMENTATION (FIPS 180-4, zero heap, ESP32 & ESP8266)
// ============================================================================
static const uint32_t SHA256_K[64] = {
    0x428a2f98UL, 0x71374491UL, 0xb5c0fbcfUL, 0xe9b5dba5UL, 0x3956c25bUL, 0x59f111f1UL, 0x923f82a4UL, 0xab1c5ed5UL,
    0xd807aa98UL, 0x12835b01UL, 0x243185beUL, 0x550c7dc3UL, 0x72be5d74UL, 0x80deb1feUL, 0x9bdc06a7UL, 0xc19bf174UL,
    0xe49b69c1UL, 0xefbe4786UL, 0x0fc19dc6UL, 0x240ca1ccUL, 0x2de92c6fUL, 0x4a7484aaUL, 0x5cb0a9dcUL, 0x76f988daUL,
    0x983e5152UL, 0xa831c66dUL, 0xb00327c8UL, 0xbf597fc7UL, 0xc6e00bf3UL, 0xd5a79147UL, 0x06ca6351UL, 0x14292967UL,
    0x27b70a85UL, 0x2e1b2138UL, 0x4d2c6dfcUL, 0x53380d13UL, 0x650a7354UL, 0x766a0abbUL, 0x81c2c92eUL, 0x92722c85UL,
    0xa2bfe8a1UL, 0xa81a664bUL, 0xc24b8b70UL, 0xc76c51a3UL, 0xd192e819UL, 0xd6990624UL, 0xf40e3585UL, 0x106aa070UL,
    0x19a4c116UL, 0x1e376c08UL, 0x2748774cUL, 0x34b0bcb5UL, 0x391c0cb3UL, 0x4ed8aa4aUL, 0x5b9cca4fUL, 0x682e6ff3UL,
    0x748f82eeUL, 0x78a5636fUL, 0x84c87814UL, 0x8cc70208UL, 0x90befffaUL, 0xa4506cebUL, 0xbef9a3f7UL, 0xc67178f2UL
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

static inline uint32_t rotl32(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32 - n));
}

static void sha256Transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 3]));
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

void ClusterCrypto::sha256(const uint8_t* data, size_t len, uint8_t outHash[32]) {
    uint32_t state[8] = {
        0x6a09e667UL, 0xbb67ae85UL, 0x3c6ef372UL, 0xa54ff53aUL,
        0x510e527fUL, 0x9b05688cUL, 0x1f83d9abUL, 0x5be0cd19UL
    };

    size_t offset = 0;
    while (len - offset >= 64) {
        sha256Transform(state, data + offset);
        offset += 64;
    }

    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - offset;
    if (rem > 0) {
        memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80;

    size_t totalBlocks = (rem >= 56) ? 2 : 1;
    uint64_t bitLen = static_cast<uint64_t>(len) * 8ULL;
    size_t lenPos = totalBlocks * 64 - 8;
    for (int i = 0; i < 8; ++i) {
        tail[lenPos + i] = static_cast<uint8_t>((bitLen >> ((7 - i) * 8)) & 0xFF);
    }

    sha256Transform(state, tail);
    if (totalBlocks == 2) {
        sha256Transform(state, tail + 64);
    }

    for (int i = 0; i < 8; ++i) {
        outHash[i * 4]     = static_cast<uint8_t>((state[i] >> 24) & 0xFF);
        outHash[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xFF);
        outHash[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xFF);
        outHash[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xFF);
    }
}

void ClusterCrypto::deriveNetworkKeys(const char* passphrase, uint8_t networkId,
                                      uint8_t outInstallKey[32], uint8_t outBroadcastKey[32]) {
    char buf[160];
    int n1 = snprintf(buf, sizeof(buf), "EspHaCluster-INSTALL-v1:%u:%s", networkId, passphrase ? passphrase : "");
    sha256(reinterpret_cast<const uint8_t*>(buf), (n1 > 0) ? static_cast<size_t>(n1) : 0, outInstallKey);

    int n2 = snprintf(buf, sizeof(buf), "EspHaCluster-BCAST-v1:%u:%s", networkId, passphrase ? passphrase : "");
    sha256(reinterpret_cast<const uint8_t*>(buf), (n2 > 0) ? static_cast<size_t>(n2) : 0, outBroadcastKey);
}

void ClusterCrypto::generateRandomKey(uint8_t outKey[32]) {
    uint8_t entropy[48];
    for (size_t i = 0; i < sizeof(entropy); i += 4) {
#if defined(ESP32)
        uint32_t r = esp_random();
#elif defined(ESP8266)
        uint32_t r = RANDOM_REG32;
#else
        uint32_t r = static_cast<uint32_t>(micros()) ^ static_cast<uint32_t>(random(0x7FFFFFFF));
#endif
        r ^= static_cast<uint32_t>(micros() << (i % 13));
        memcpy(entropy + i, &r, 4);
    }
    sha256(entropy, sizeof(entropy), outKey);
}

// ============================================================================
// 2. CHACHA20 + POLY1305 AEAD (RFC 8439)
// ============================================================================
static inline uint32_t load32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline void store32LE(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

#define CHACHA_QR(a, b, c, d)       \
    do {                            \
        a += b; d ^= a; d = rotl32(d, 16); \
        c += d; b ^= c; b = rotl32(b, 12); \
        a += b; d ^= a; d = rotl32(d, 8);  \
        c += d; b ^= c; b = rotl32(b, 7);  \
    } while (0)

static void chacha20Block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t outBlock[64]) {
    uint32_t st[16];
    st[0]  = 0x61707865UL; // "expa"
    st[1]  = 0x3320646eUL; // "nd 3"
    st[2]  = 0x79622d32UL; // "2-by"
    st[3]  = 0x6b206574UL; // "te k"
    for (int i = 0; i < 8; ++i) {
        st[4 + i] = load32LE(key + i * 4);
    }
    st[12] = counter;
    st[13] = load32LE(nonce);
    st[14] = load32LE(nonce + 4);
    st[15] = load32LE(nonce + 8);

    uint32_t w[16];
    memcpy(w, st, sizeof(w));

    for (int i = 0; i < 10; ++i) {
        CHACHA_QR(w[0], w[4], w[8],  w[12]);
        CHACHA_QR(w[1], w[5], w[9],  w[13]);
        CHACHA_QR(w[2], w[6], w[10], w[14]);
        CHACHA_QR(w[3], w[7], w[11], w[15]);
        CHACHA_QR(w[0], w[5], w[10], w[15]);
        CHACHA_QR(w[1], w[6], w[11], w[12]);
        CHACHA_QR(w[2], w[7], w[8],  w[13]);
        CHACHA_QR(w[3], w[4], w[9],  w[14]);
    }

    for (int i = 0; i < 16; ++i) {
        store32LE(outBlock + i * 4, w[i] + st[i]);
    }
}

static void chacha20Xor(const uint8_t key[32], uint32_t startCounter, const uint8_t nonce[12],
                        const uint8_t* in, size_t len, uint8_t* out) {
    uint8_t ks[64];
    uint32_t ctr = startCounter;
    size_t offset = 0;
    while (offset < len) {
        chacha20Block(key, ctr++, nonce, ks);
        size_t chunk = (len - offset > 64) ? 64 : (len - offset);
        for (size_t i = 0; i < chunk; ++i) {
            out[offset + i] = in[offset + i] ^ ks[i];
        }
        offset += chunk;
    }
}

// Poly1305 authenticator (32-bit limbs, exact 130-bit modular arithmetic, RFC 8439)
struct Poly1305Ctx {
    uint32_t r[5];
    uint32_t h[5];
    uint32_t pad[4];
};

static void poly1305Init(Poly1305Ctx& ctx, const uint8_t otk[32]) {
    ctx.r[0] = (load32LE(otk +  0)     ) & 0x3ffffffUL;
    ctx.r[1] = (load32LE(otk +  3) >> 2) & 0x3ffff03UL;
    ctx.r[2] = (load32LE(otk +  6) >> 4) & 0x3ffc0ffUL;
    ctx.r[3] = (load32LE(otk +  9) >> 6) & 0x3f03fffUL;
    ctx.r[4] = (load32LE(otk + 12) >> 8) & 0x00fffffUL;

    for (int i = 0; i < 5; ++i) ctx.h[i] = 0;
    for (int i = 0; i < 4; ++i) ctx.pad[i] = load32LE(otk + 16 + i * 4);
}

static void poly1305Blocks(Poly1305Ctx& ctx, const uint8_t* m, size_t bytes) {
    const uint32_t hibit = 1UL << 24;
    uint32_t r0 = ctx.r[0], r1 = ctx.r[1], r2 = ctx.r[2], r3 = ctx.r[3], r4 = ctx.r[4];
    uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = ctx.h[0], h1 = ctx.h[1], h2 = ctx.h[2], h3 = ctx.h[3], h4 = ctx.h[4];

    while (bytes >= 16) {
        h0 += (load32LE(m +  0)     ) & 0x3ffffffUL;
        h1 += (load32LE(m +  3) >> 2) & 0x3ffffffUL;
        h2 += (load32LE(m +  6) >> 4) & 0x3ffffffUL;
        h3 += (load32LE(m +  9) >> 6) & 0x3ffffffUL;
        h4 += (load32LE(m + 12) >> 8) | hibit;

        uint64_t d0 = (uint64_t)h0*r0 + (uint64_t)h1*s4 + (uint64_t)h2*s3 + (uint64_t)h3*s2 + (uint64_t)h4*s1;
        uint64_t d1 = (uint64_t)h0*r1 + (uint64_t)h1*r0 + (uint64_t)h2*s4 + (uint64_t)h3*s3 + (uint64_t)h4*s2;
        uint64_t d2 = (uint64_t)h0*r2 + (uint64_t)h1*r1 + (uint64_t)h2*r0 + (uint64_t)h3*s4 + (uint64_t)h4*s3;
        uint64_t d3 = (uint64_t)h0*r3 + (uint64_t)h1*r2 + (uint64_t)h2*r1 + (uint64_t)h3*r0 + (uint64_t)h4*s4;
        uint64_t d4 = (uint64_t)h0*r4 + (uint64_t)h1*r3 + (uint64_t)h2*r2 + (uint64_t)h3*r1 + (uint64_t)h4*r0;

        uint32_t c;
        c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffUL; d1 += c;
        c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffUL; d2 += c;
        c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffUL; d3 += c;
        c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffUL; d4 += c;
        c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffUL; h0 += c * 5;
        c = h0 >> 26; h0 &= 0x3ffffffUL; h1 += c;

        m += 16;
        bytes -= 16;
    }

    ctx.h[0] = h0; ctx.h[1] = h1; ctx.h[2] = h2; ctx.h[3] = h3; ctx.h[4] = h4;
}

static void poly1305UpdatePadded(Poly1305Ctx& ctx, const uint8_t* data, size_t len) {
    size_t fullLen = (len / 16) * 16;
    if (fullLen > 0) {
        poly1305Blocks(ctx, data, fullLen);
    }
    size_t rem = len - fullLen;
    if (rem > 0) {
        uint8_t padBlock[16];
        memset(padBlock, 0, sizeof(padBlock));
        memcpy(padBlock, data + fullLen, rem);
        poly1305Blocks(ctx, padBlock, 16);
    }
}

static void poly1305Finish(Poly1305Ctx& ctx, uint8_t mac16[16]) {
    uint32_t h0 = ctx.h[0], h1 = ctx.h[1], h2 = ctx.h[2], h3 = ctx.h[3], h4 = ctx.h[4];
    uint32_t c;
    c = h1 >> 26; h1 &= 0x3ffffffUL; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffffUL; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffffUL; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffffUL; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x3ffffffUL; h1 += c;

    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffffUL;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffffUL;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffffUL;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffffUL;
    uint32_t g4 = h4 + c - (1UL << 26);

    uint32_t mask = (g4 >> 31) - 1;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;
    h3 = (h3 & mask) | g3;
    h4 = (h4 & mask) | g4;

    h0 = (h0 | (h1 << 26)) & 0xffffffffUL;
    h1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffffUL;
    h2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffffUL;
    h3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffffUL;

    uint64_t f;
    f = (uint64_t)h0 + ctx.pad[0]; h0 = (uint32_t)f;
    f = (uint64_t)h1 + ctx.pad[1] + (f >> 32); h1 = (uint32_t)f;
    f = (uint64_t)h2 + ctx.pad[2] + (f >> 32); h2 = (uint32_t)f;
    f = (uint64_t)h3 + ctx.pad[3] + (f >> 32); h3 = (uint32_t)f;

    store32LE(mac16 +  0, h0);
    store32LE(mac16 +  4, h1);
    store32LE(mac16 +  8, h2);
    store32LE(mac16 + 12, h3);
}

void ClusterCrypto::buildNonceFromHeader(const FrameHeader& hdr, uint8_t outNonce[12]) {
    // NOTA IMPORTANTE MULTI-HOP:
    // Poiche' durante l'inoltro Multi-Hop tra Gateway i campi `flags` (TTL) e `hopCount` cambiano,
    // il Nonce e l'AAD autenticati usano una copia normalizzata dell'header con TTL=0 e hopCount=0!
    store32LE(outNonce + 0, hdr.srcNodeId);
    store32LE(outNonce + 4, hdr.seqNonce);
    outNonce[8]  = static_cast<uint8_t>(hdr.bootCount & 0xFF);
    outNonce[9]  = static_cast<uint8_t>((hdr.bootCount >> 8) & 0xFF);
    outNonce[10] = hdr.networkId;
    outNonce[11] = hdr.pktType;
}

static FrameHeader normalizeHeaderForAAD(const FrameHeader& hdr) {
    FrameHeader norm = hdr;
    setFrameTtl(norm.flags, 0); // Ignora decremento TTL nei salti multi-hop
    norm.hopCount = 0;          // Ignora incremento hopCount nei salti multi-hop
    return norm;
}

static void computeAeadTag(const uint8_t key[32], const uint8_t nonce[12],
                           const FrameHeader& normHdr,
                           const uint8_t* ciphertext, size_t cipherLen,
                           uint8_t outTag[AUTH_TAG_LEN]) {
    uint8_t block0[64];
    chacha20Block(key, 0, nonce, block0);

    Poly1305Ctx poly;
    poly1305Init(poly, block0);

    poly1305UpdatePadded(poly, reinterpret_cast<const uint8_t*>(&normHdr), sizeof(FrameHeader));
    poly1305UpdatePadded(poly, ciphertext, cipherLen);

    uint8_t lengths[16];
    memset(lengths, 0, sizeof(lengths));
    store32LE(lengths + 0, static_cast<uint32_t>(sizeof(FrameHeader)));
    store32LE(lengths + 8, static_cast<uint32_t>(cipherLen));
    poly1305Blocks(poly, lengths, 16);

    uint8_t fullMac[16];
    poly1305Finish(poly, fullMac);
    memcpy(outTag, fullMac, AUTH_TAG_LEN);
}

void ClusterCrypto::encryptAEAD(const uint8_t key[32], const FrameHeader& hdr,
                                const uint8_t* plaintext, size_t plainLen,
                                uint8_t* outCiphertext, uint8_t outTag[AUTH_TAG_LEN]) {
    uint8_t nonce[12];
    buildNonceFromHeader(hdr, nonce);
    if (plainLen > 0) {
        chacha20Xor(key, 1, nonce, plaintext, plainLen, outCiphertext);
    }
    FrameHeader normHdr = normalizeHeaderForAAD(hdr);
    computeAeadTag(key, nonce, normHdr, outCiphertext, plainLen, outTag);
}

bool ClusterCrypto::decryptAEAD(const uint8_t key[32], const FrameHeader& hdr,
                                const uint8_t* ciphertext, size_t cipherLen,
                                const uint8_t inTag[AUTH_TAG_LEN], uint8_t* outPlaintext) {
    uint8_t nonce[12];
    buildNonceFromHeader(hdr, nonce);
    FrameHeader normHdr = normalizeHeaderForAAD(hdr);

    uint8_t expectedTag[AUTH_TAG_LEN];
    computeAeadTag(key, nonce, normHdr, ciphertext, cipherLen, expectedTag);

    // Confronto in tempo costante anti-timing-attack
    uint8_t diff = 0;
    for (size_t i = 0; i < AUTH_TAG_LEN; ++i) {
        diff |= (expectedTag[i] ^ inTag[i]);
    }
    if (diff != 0) {
        return false;
    }

    if (cipherLen > 0) {
        chacha20Xor(key, 1, nonce, ciphertext, cipherLen, outPlaintext);
    }
    return true;
}

bool ClusterCrypto::selfTestRfc8439() {
    // Official IETF RFC 8439 Section 2.8.2 Test Vector
    static const uint8_t k[32] = {
        0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
        0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f
    };
    static const uint8_t nonce[12] = {
        0x07,0x00,0x00,0x00, 0x40,0x41,0x42,0x43, 0x44,0x45,0x46,0x47
    };
    static const uint8_t aad[12] = {
        0x50,0x51,0x52,0x53,0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7
    };
    static const char* msg = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    static const uint8_t expectedTag[16] = {
        0x1a,0xe1,0x0b,0x59,0x4f,0x09,0xe2,0x6a,0x7e,0x90,0x2e,0xcb,0xd0,0x60,0x06,0x91
    };

    const size_t mLen = 114;
    uint8_t cipher[114];
    chacha20Xor(k, 1, nonce, reinterpret_cast<const uint8_t*>(msg), mLen, cipher);

    uint8_t block0[64];
    chacha20Block(k, 0, nonce, block0);
    Poly1305Ctx poly;
    poly1305Init(poly, block0);
    poly1305UpdatePadded(poly, aad, sizeof(aad));
    poly1305UpdatePadded(poly, cipher, mLen);

    uint8_t lengths[16] = {0};
    store32LE(lengths + 0, sizeof(aad));
    store32LE(lengths + 8, mLen);
    poly1305Blocks(poly, lengths, 16);

    uint8_t tag[16];
    poly1305Finish(poly, tag);
    return (memcmp(tag, expectedTag, 16) == 0);
}

} // namespace esphacluster
