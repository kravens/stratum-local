# Stratum-WS (`stratum-wsd`)

> **Binary WebSocket Mining Protocol with Cap'n Proto Serialization & Consensus Pre-Validation**

`stratum-ws` is the reference implementation and tooling repository for the **Stratum-WS** mining protocol specified in [BIP: Stratum-WS (`bip-stratum-ws.md`)](file:///home/mutatrum/workspace-mut/bips/bip-stratum-ws.md).

It bridges Bitcoin Core v32+ multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) over a single binary WebSocket port.

---

## Key Features

* **Single-Port WebSocket Transport (RFC 6455):** Uses port `8336` (`ws://`) or `8337` (`wss://`) with subprotocol `stratum-ws.capnp.v1`. No multi-port routing or complex firewall setups.
* **Cap'n Proto Zero-Copy Serialization:** Embedded-friendly binary schema that eliminates JSON heap fragmentation, ASCII string parsing, and hexadecimal decoding on microcontrollers.
* **Negotiated Sovereignty Profile:** Open candidate block templates by default, with optional delegation for payouts, graffiti, or soft fork voting. Solves the "20-Miner Farm" problem with zero-configuration cold storage injection.
* **Consensus Pre-Validation:** Leverages Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to validate custom coinbase constructions, BIP 34 height commitments, and BIP 141 SegWit commitments on lower-difficulty shares before a block is solved.
* **Non-Custodial Fee & Output Injection:** Intermediary proxies and pools can inject mandatory fee payouts with $\mathcal{O}(1)$ computational complexity (0 SHA-256 hashes, 0 Merkle recalculations).
* **Stateless Rolling Counter (LEB128):** Disjoint extranonce search spaces across all fleet devices without static wire range reservation.
* **Single MTU Efficiency:** All candidate mining jobs fit within ~804–844 bytes ($\le 58\%$ of standard 1,448-byte TCP MSS), preventing network fragmentation and Wi-Fi packet assembly jitter.

---

## Repository Structure

* [`proto/stratum.capnp`](file:///home/mutatrum/workspace-mut/stratum-ws/proto/stratum.capnp): Canonical Cap'n Proto wire protocol definition.
* [`IMPLEMENTATION_PLAN.md`](file:///home/mutatrum/workspace-mut/stratum-ws/IMPLEMENTATION_PLAN.md): Detailed 6-phase engineering implementation plan, subsystem specifications, and test matrix for `stratum-wsd`.
* `src/`: C++20 reference companion daemon (`stratum-wsd`) source code *(in development)*.
* `tests/`: Unit tests, Python regtest integration suite, and fuzz targets.

---

## Quickstart & Build Instructions

### Prerequisites
* CMake 3.20+
* Clang 14+ or GCC 11+ (C++20 support)
* Cap'n Proto compiler and C++ runtime (`capnproto`, `libcapnp-dev`)
* OpenSSL (`libssl-dev`)

### Compiling the Schema
```bash
capnp compile -I/usr/include -oc++ proto/stratum.capnp
```

### Building the Daemon
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
ctest --output-on-failure
```

---

## Documentation & Specification

* **Protocol Specification:** [bip-stratum-ws.md](file:///home/mutatrum/workspace-mut/bips/bip-stratum-ws.md)
* **Implementation Roadmap:** [IMPLEMENTATION_PLAN.md](file:///home/mutatrum/workspace-mut/stratum-ws/IMPLEMENTATION_PLAN.md)
* **Upstream Bitcoin Core IPC:** [interfaces::Mining](file:///home/mutatrum/workspace-mut/bitcoin/src/ipc/capnp/mining.capnp)

---

## License

BSD-2-Clause OR CC0-1.0 (Conforming to BIP standards).
