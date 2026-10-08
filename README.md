# Stratum Local (`stratum-locald`)

> **Binary Mining Protocol for Local Networks with Cap'n Proto Serialization & Consensus Pre-Validation**

`stratum-local` is the reference implementation and companion daemon repository for the **Stratum Local** mining protocol specified in [BIP: Stratum Local (`bip-stratum-local.md`)](file:///home/mutatrum/workspace-mut/bips/bip-stratum-local.md).

It bridges Bitcoin Core v32+ (and v31.1) multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) using a lightweight binary protocol.

---

## Key Features

* **Default Transport: Direct Framed TCP (`stratum+tcp://`):** Uses port `8336` with a simple 4-byte big-endian length prefix and unpacked Cap'n Proto messages. Cleanly decoupled from TLS; wide-area public deployments encapsulate port `8337` (`stratum+tcp+tls://`) via standard reverse proxies (HAProxy, stunnel, Caddy).
* **Optional Multicast Job Distribution (`stratum+mcast://`):** UDP multicast job distribution fits an entire candidate block template into a single ~800–850 byte datagram for $\mathcal{O}(1)$ distribution across dense mining farms.
* **Standalone Companion Proxies:** Edge gateways such as `stratum-ws-proxy` decouple browser WebSockets and JSON observability, keeping the core mining engine isolated.
* **Vendored Bitcoin Core SHA-256 & Zero Crypto Dependencies:** Incorporates Bitcoin Core's hardware-accelerated `CSHA256` (AVX2, SSE4.1, x86 SHA-NI, ARMv8 Crypto), eliminating all external `libssl`/`libcrypto` dependencies.
* **Cap'n Proto Zero-Copy Serialization:** Embedded-friendly binary schema that eliminates JSON heap fragmentation, ASCII string parsing, and hexadecimal decoding on microcontrollers.
* **Open & Delegated Templates:** Autonomous miners can specify custom payout addresses and soft-fork versionbits, while fleet managers can configure centralized cold-storage payouts with `unallocatedRewardSats = 0`.
* **Consensus Pre-Validation:** Leverages Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to validate custom coinbase constructions, BIP 34 height commitments, and BIP 141 SegWit commitments on lower-difficulty shares before a block is solved.
* **Non-Custodial Fee & Output Injection:** Intermediary proxies and pools can inject mandatory fee payouts with $\mathcal{O}(1)$ computational complexity (0 SHA-256 hashes, 0 Merkle recalculations).
* **Stateless Rolling Counter (LEB128):** Disjoint extranonce search spaces across all fleet devices without static wire range reservation.
* **Single MTU Efficiency:** All candidate mining jobs fit within ~800–850 bytes ($\le 58\%$ of standard 1,448-byte TCP MSS), preventing network fragmentation and Wi-Fi packet assembly jitter.

---

## Repository Structure

* [`proto/stratum.capnp`](proto/stratum.capnp): Canonical Cap'n Proto wire protocol definition conforming to `bip-stratum-local`.
* `include/stratum-local/`: Public C++ headers (`tcp_server.h`, `mining_client.h`, `common.h`).
* `src/net/`: Direct Framed TCP server (`tcp_server.cpp`) and UDP multicast publisher (`multicast.cpp`).
* `src/ipc/`: Bitcoin Core IPC bridge (`mining_client.cpp`).
* `src/crypto/`: Vendored Bitcoin Core SHA-256 with SIMD acceleration (`CSHA256`, `SHA256D64`).
* `src/proxies/`: Companion gateways (`ws_proxy_main.cpp` -> `stratum-ws-proxy`).
* `src/main.cpp`: Main companion daemon executable (`stratum-locald`).
* `tools/stratum_miner_sim.cpp`: Simulated hardware miner client for testing and verification.
* `tests/unit/`: Unit test suite (Cap'n Proto wire serialization, TCP server, IPC bridge, varints).
* `tests/regtest/`: Python regtest integration suite with Bitcoin Core multiprocess node.

---

## Quickstart & Build Instructions

### Prerequisites
* CMake 3.20+
* Clang 14+ or GCC 11+ (C++20 support)
* Cap'n Proto compiler and C++ runtime (`capnproto`, `libcapnp-dev`)

### Compiling & Testing
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
ctest --output-on-failure
```

### Running Regtest Integration Test
```bash
python3 tests/regtest/01_solo_mining_regtest.py
```

---

## Documentation & Specification

* **Protocol Specification:** [bip-stratum-local.md](file:///home/mutatrum/workspace-mut/bips/bip-stratum-local.md)
* **Upstream Bitcoin Core IPC:** [interfaces::Mining](file:///home/mutatrum/workspace-mut/bitcoin/src/ipc/capnp/mining.capnp)

---

## License

BSD-2-Clause OR CC0-1.0 (Conforming to BIP standards).
