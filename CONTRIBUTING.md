# Contributing to EspHaCluster

Thank you for your interest in contributing to **EspHaCluster**.

## Development & Verification Standards

1. **Zero Heap Fragmentation**: Core packet processing, cryptography, and routing paths must operate exclusively on fixed-size stack or static structures suitable for 24/7/365 embedded deployment on constrained SRAM targets (ESP8266 80 KB RAM, ESP32 320 KB RAM).
2. **Multi-Architecture Compilation**: Every Pull Request must compile with zero warnings (`-Wall -Wextra`) across all CI targets:
   - `esp32doit-devkit-v1` (Xtensa Dual-Core LX6)
   - `esp32-c3-devkitm-1` (RISC-V Single-Core)
   - `d1_mini` (ESP8266 Tensilica L106)
3. **Wire Compatibility**: Any change to `ClusterProtocol.h` must respect the 250-byte ESP-NOW v1 MTU limit and pass `ClusterCrypto::selfTestRfc8439()`.

## Contributor License Agreement (CLA)

`EspHaCluster` is distributed under a **Dual-License** model (**GNU GPLv3** for open-source projects, and a **Commercial License** for closed-source proprietary products).

By submitting a Pull Request, patch, or code contribution to this repository, you confirm that:
1. The contribution is your original work and you have the legal right to submit it.
2. You grant the project maintainer (`lellosant`) a perpetual, worldwide, non-exclusive, royalty-free, irrevocable license to use, modify, sublicense, and distribute your contribution under **both** the **GNU General Public License v3.0** and **any separate Commercial License** offered by the maintainer.
