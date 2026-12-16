# Security Policy & Cryptographic Architecture

## Cryptographic Design
`EspHaCluster` was designed from the ground up to avoid the severe security and scalability limitations of native ESP-NOW CCMP encryption (which cannot encrypt broadcast frames and is capped at 6 encrypted peers on ESP8266):

1. **Full 128-bit Tag IETF RFC 8439 `ChaCha20-Poly1305` AEAD**:
   - 256-bit keys, 96-bit unique nonces (`srcNodeId || seqNonce || bootCount || networkId || pktType`), and **untruncated 128-bit (16-byte) Poly1305 authentication tags**.
   - Verified at startup against the official **IETF RFC 8439 Section 2.8.2** cryptographic test vector (`ClusterCrypto::selfTestRfc8439()`).
   - Both **Unicast** and **Broadcast** frames (including Leader Election, Heartbeats, and Whitelist Sync) are authenticated, preventing rogue leader injection.
2. **End-to-End Multi-Hop Authentication**:
   - Header `TTL` and `hopCount` fields are normalized during AAD calculation, allowing intermediate Wi-Fi-less Range Extender Gateways to relay multi-hop packets **without possessing the leaf node's private 256-bit `NODE_KEY`**.
3. **60-Second Home Assistant Pairing & Per-Node 256-bit Hardware Keys**:
   - New battery/leaf sensors request pairing encrypted under the `InstallKey` (SHA-256 derived from `installPassphrase`).
   - Only while the 60-second Pairing window is explicitly opened from Home Assistant does the Leader mint a unique hardware-TRNG 256-bit `NODE_KEY` for that sensor and synchronize it across all Standby Gateways.
4. **Instant Cluster-Wide Node Revocation & Anti-Replay**:
   - Strictly monotonic `(bootCount, seqNonce)` tracking blocks replay attacks across Deep Sleep cycles (persisted in zero-wear RTC RAM) and cold reboots (persisted in NVS/LittleFS).
   - Entering a node's 8-digit hex ID into the Home Assistant **Revoke Node** entity immediately blacklists that node across all Gateways in the mesh.

## Reporting a Vulnerability
Please report suspected cryptographic or protocol vulnerabilities privately via GitHub Security Advisories before opening a public issue.
